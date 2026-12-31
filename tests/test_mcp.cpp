/*
 * test_mcp.c — Tests for the MCP server module.
 *
 * Covers: JSON-RPC parsing, MCP protocol, tool dispatch, tool handlers.
 */
#include "../src/foundation/compat.h"
#include "../src/foundation/compat_fs.h" /* cbm_unlink / cbm_rmdir */
#include "../src/foundation/log.h"     /* cbm_log_set_sink — routing capture */
#include "../src/foundation/sha256.h"
#include "../src/foundation/str_util.h" /* CBM_CROSS_REPO_DB_FILENAME */
#include "test_framework.h"
#include <algorithm>
#include <vector>
#include "test_helpers.h" /* th_write_file / th_rmtree / th_mktempdir */
#include <mcp/mcp.h>
#include <mcp/mcp_internal.h> /* cbm_detect_node_in_hunks (#1363) */
#include <mcp/index_supervisor.h>
#include <mcp/store_meta.h> /* custom-name cwd resolution test */
#include <pipeline/pipeline.h>
#include <pipeline/pass_cross_repo.h>
#include <store/store.h>
#include <yyjson/yyjson.h>
#include <sqlite3.h> /* legacy four-column nodes_fts fixture (#518) */
#include <initializer_list>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <fcntl.h>
#include <locale.h> /* newlocale: the in-process search_code scan's UTF-8 case */
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <xlocale.h>
#endif
#endif

TEST(mcp_tool_result_validation_rejects_partial_response) {
    bool is_error = true;
    ASSERT_TRUE(cbm_mcp_tool_result_valid("{\"content\":[],\"isError\":false}", &is_error));
    ASSERT_FALSE(is_error);
    ASSERT_FALSE(cbm_mcp_tool_result_valid("{\"content\":[", &is_error));
    ASSERT_FALSE(cbm_mcp_tool_result_valid("{\"content\":[],\"isError\":\"false\"}", &is_error));
    PASS();
}

TEST(mcp_tool_deadlines_are_bounded_and_tool_specific) {
    const char *saved = getenv("CBM_TOOL_TIMEOUT_S");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_unsetenv("CBM_TOOL_TIMEOUT_S");
    ASSERT_EQ(cbm_tool_timeout_ms("get_graph_schema"), 30000);
    ASSERT_EQ(cbm_tool_timeout_ms("list_projects"), 90000);
    ASSERT_EQ(cbm_tool_timeout_ms("index_status"), 90000);
    ASSERT_EQ(cbm_tool_timeout_ms("search_graph"), 90000);
    ASSERT_EQ(cbm_tool_timeout_ms("query_graph"), 90000);
    ASSERT_EQ(cbm_tool_timeout_ms("get_architecture"), 90000);
    cbm_setenv("CBM_TOOL_TIMEOUT_S", "7", 1);
    ASSERT_EQ(cbm_tool_timeout_ms("search_graph"), 7000);
    ASSERT_EQ(cbm_tool_timeout_ms("query_graph"), 7000);
    if (saved_copy) {
        cbm_setenv("CBM_TOOL_TIMEOUT_S", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_TOOL_TIMEOUT_S");
    }
    PASS();
}

TEST(mcp_tool_worker_name_rejects_option_injection) {
    ASSERT_TRUE(cbm_tool_worker_name_safe("search_graph"));
    ASSERT_FALSE(cbm_tool_worker_name_safe("--response-out"));
    ASSERT_FALSE(cbm_tool_worker_name_safe("search-graph"));
    ASSERT_FALSE(cbm_tool_worker_name_safe(""));
    ASSERT_FALSE(cbm_tool_worker_name_safe(NULL));
    PASS();
}

TEST(mcp_update_check_can_be_disabled) {
    const char *saved = getenv("CBM_UPDATE_CHECK");
    char *saved_copy = saved ? strdup(saved) : NULL;

    cbm_unsetenv("CBM_UPDATE_CHECK");
    ASSERT_TRUE(cbm_mcp_update_check_enabled());
    cbm_setenv("CBM_UPDATE_CHECK", "0", 1);
    ASSERT_FALSE(cbm_mcp_update_check_enabled());
    cbm_setenv("CBM_UPDATE_CHECK", "1", 1);
    ASSERT_TRUE(cbm_mcp_update_check_enabled());

    if (saved_copy) {
        cbm_setenv("CBM_UPDATE_CHECK", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_UPDATE_CHECK");
    }
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC PARSING
 * ══════════════════════════════════════════════════════════════════ */

TEST(jsonrpc_parse_request) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                       "\"params\":{\"capabilities\":{}}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.jsonrpc, "2.0");
    ASSERT_STR_EQ(req.method, "initialize");
    ASSERT_EQ(req.id, 1);
    ASSERT_TRUE(req.has_id);
    ASSERT_NOT_NULL(req.params_raw);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_notification) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.method, "notifications/initialized");
    ASSERT_FALSE(req.has_id);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_invalid) {
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse("not json", &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_tools_call) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
                       "\"params\":{\"name\":\"search_graph\","
                       "\"arguments\":{\"label\":\"Function\",\"limit\":5}}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.method, "tools/call");
    ASSERT_EQ(req.id, 42);
    ASSERT_NOT_NULL(req.params_raw);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

/* issue #253: JSON-RPC 2.0 §4 permits string ids (Claude Desktop sends them
 * for "initialize"). Previously strtol-coerced to 0; must be preserved. */
TEST(jsonrpc_parse_string_id_issue253) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":\"init-abc\",\"method\":\"initialize\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(req.has_id);
    ASSERT_NOT_NULL(req.id_str);
    ASSERT_STR_EQ(req.id_str, "init-abc");
    cbm_jsonrpc_request_free(&req);

    /* A purely non-numeric string would have become 0 under strtol. */
    const char *line2 = "{\"jsonrpc\":\"2.0\",\"id\":\"xyz\",\"method\":\"ping\"}";
    cbm_jsonrpc_request_t req2 = {0};
    ASSERT_EQ(cbm_jsonrpc_parse(line2, &req2), 0);
    ASSERT_NOT_NULL(req2.id_str);
    ASSERT_STR_EQ(req2.id_str, "xyz");
    cbm_jsonrpc_request_free(&req2);
    PASS();
}

/* issue #253: the response must echo the string id verbatim, not as a number. */
TEST(jsonrpc_format_response_string_id_issue253) {
    cbm_jsonrpc_response_t resp = {
        .id_str = "init-abc",
        .result_json = "{\"ok\":true}",
    };
    char *json = cbm_jsonrpc_format_response(&resp);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"id\":\"init-abc\""));
    /* Must NOT have coerced to a numeric id. */
    ASSERT_NULL(strstr(json, "\"id\":0"));
    free(json);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC FORMATTING
 * ══════════════════════════════════════════════════════════════════ */

TEST(jsonrpc_format_response) {
    cbm_jsonrpc_response_t resp = {
        .id = 1,
        .result_json = "{\"name\":\"code-cortex-mcp\"}",
    };
    char *json = cbm_jsonrpc_format_response(&resp);
    ASSERT_NOT_NULL(json);
    /* Should contain jsonrpc, id, and result */
    ASSERT_NOT_NULL(strstr(json, "\"jsonrpc\":\"2.0\""));
    ASSERT_NOT_NULL(strstr(json, "\"id\":1"));
    ASSERT_NOT_NULL(strstr(json, "\"result\""));
    free(json);
    PASS();
}

TEST(jsonrpc_format_error) {
    char *json = cbm_jsonrpc_format_error(5, -32600, "Invalid Request");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"id\":5"));
    ASSERT_NOT_NULL(strstr(json, "\"error\""));
    ASSERT_NOT_NULL(strstr(json, "-32600"));
    ASSERT_NOT_NULL(strstr(json, "Invalid Request"));
    free(json);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  MCP PROTOCOL HELPERS
 * ══════════════════════════════════════════════════════════════════ */

TEST(mcp_initialize_response) {
    /* Default (no params): returns latest supported version */
    char *json = cbm_mcp_initialize_response(NULL);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "code-cortex-mcp"));
    ASSERT_NOT_NULL(strstr(json, "capabilities"));
    ASSERT_NOT_NULL(strstr(json, "tools"));
    ASSERT_NOT_NULL(strstr(json, "2025-11-25"));
    free(json);

    /* Client requests a supported version: server echoes it */
    json = cbm_mcp_initialize_response("{\"protocolVersion\":\"2024-11-05\"}");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "2024-11-05"));
    free(json);

    json = cbm_mcp_initialize_response("{\"protocolVersion\":\"2025-06-18\"}");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "2025-06-18"));
    free(json);

    /* Client requests unknown version: server returns its latest */
    json = cbm_mcp_initialize_response("{\"protocolVersion\":\"9999-01-01\"}");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "2025-11-25"));
    free(json);
    PASS();
}

TEST(mcp_tools_list) {
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    /* Should contain all 14 tools */
    ASSERT_NOT_NULL(strstr(json, "index_repository"));
    ASSERT_NOT_NULL(strstr(json, "search_graph"));
    ASSERT_NOT_NULL(strstr(json, "query_graph"));
    ASSERT_NOT_NULL(strstr(json, "trace_path"));
    ASSERT_NOT_NULL(strstr(json, "get_code_snippet"));
    ASSERT_NOT_NULL(strstr(json, "get_graph_schema"));
    ASSERT_NOT_NULL(strstr(json, "get_architecture"));
    ASSERT_NOT_NULL(strstr(json, "search_code"));
    ASSERT_NOT_NULL(strstr(json, "list_projects"));
    ASSERT_NOT_NULL(strstr(json, "delete_project"));
    ASSERT_NOT_NULL(strstr(json, "index_status"));
    ASSERT_NOT_NULL(strstr(json, "detect_changes"));
    ASSERT_NOT_NULL(strstr(json, "manage_adr"));
    ASSERT_NOT_NULL(strstr(json, "ingest_traces"));
    free(json);
    PASS();
}

TEST(mcp_tools_array_schemas_have_items) {
    /* VS Code 1.112+ rejects array schemas without "items" (see
     * https://github.com/microsoft/vscode/issues/248810).
     * Walk every tool's inputSchema and verify that every "type":"array"
     * property also contains "items". */
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);

    /* Scan for all occurrences of "type":"array" — each must be followed
     * by "items" before the next closing brace of that property. */
    const char *p = json;
    while ((p = strstr(p, "\"type\":\"array\"")) != NULL) {
        /* Find the enclosing '}' for this property object */
        const char *end = strchr(p, '}');
        ASSERT_NOT_NULL(end);
        /* "items" must appear between p and end */
        size_t span = (size_t)(end - p);
        char *segment = (char *)malloc(span + 1);
        memcpy(segment, p, span);
        segment[span] = '\0';
        ASSERT_NOT_NULL(strstr(segment, "\"items\"")); /* array missing items */
        free(segment);
        p = end;
    }

    free(json);
    PASS();
}

TEST(mcp_text_result) {
    char *json = cbm_mcp_text_result("{\"total\":5}", false);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"type\":\"text\""));
    /* The text value is JSON-escaped inside the "text" field */
    ASSERT_NOT_NULL(strstr(json, "total"));
    ASSERT_NULL(strstr(json, "\"isError\":true"));
    free(json);
    PASS();
}

TEST(mcp_text_result_error) {
    char *json = cbm_mcp_text_result("something failed", true);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(json, "something failed"));
    free(json);
    PASS();
}

/* #1522: the three structuredContent branches, bound one test each.
 *
 * A declared outputSchema makes spec-honoring clients (Claude Code among them)
 * read structuredContent as THE result, so the key must be present exactly
 * when it carries structure — and no tool may advertise a schema its
 * payload does not always satisfy. */

TEST(mcp_text_result_object_payload_carries_structured_content) {
    char *json = cbm_mcp_text_result("{\"total\":5}", false);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"structuredContent\""));
    /* The parsed object itself, not a re-wrapped string. */
    ASSERT_NULL(strstr(json, "\"structuredContent\":{\"text\""));
    free(json);
    PASS();
}

TEST(mcp_text_result_text_payload_omits_structured_content) {
    /* A non-object payload has no structure to carry. Emitting {} here is what
     * rendered whole replies as literally "{}" in schema-honoring clients. */
    char *json = cbm_mcp_text_result("plain text answer", false);
    ASSERT_NOT_NULL(json);
    ASSERT_NULL(strstr(json, "structuredContent"));
    ASSERT_NOT_NULL(strstr(json, "plain text answer"));
    free(json);
    PASS();
}

TEST(mcp_text_result_error_carries_structured_error) {
    char *json = cbm_mcp_text_result("something failed", true);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"structuredContent\":{\"error\":\"something failed\"}"));
    ASSERT_NOT_NULL(strstr(json, "\"isError\":true"));
    free(json);
    PASS();
}

TEST(mcp_tools_list_declares_no_output_schema) {
    /* Output is payload-shaped, not schema-shaped: an error envelope and a
     * text answer do not satisfy one static schema, so no tool declares one. */
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    ASSERT_NULL(strstr(json, "outputSchema"));
    ASSERT_NOT_NULL(strstr(json, "inputSchema"));
    free(json);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  ARGUMENT EXTRACTION
 * ══════════════════════════════════════════════════════════════════ */

TEST(mcp_get_tool_name) {
    const char *params = "{\"name\":\"search_graph\",\"arguments\":{\"label\":\"Function\"}}";
    char *name = cbm_mcp_get_tool_name(params);
    ASSERT_NOT_NULL(name);
    ASSERT_STR_EQ(name, "search_graph");
    free(name);
    PASS();
}

TEST(mcp_get_arguments) {
    const char *params =
        "{\"name\":\"search_graph\",\"arguments\":{\"label\":\"Function\",\"limit\":5}}";
    char *args = cbm_mcp_get_arguments(params);
    ASSERT_NOT_NULL(args);
    ASSERT_NOT_NULL(strstr(args, "\"label\":\"Function\""));
    ASSERT_NOT_NULL(strstr(args, "\"limit\":5"));
    free(args);
    PASS();
}

TEST(mcp_get_string_arg) {
    const char *args = "{\"label\":\"Function\",\"name_pattern\":\".*Order.*\"}";
    char *val = cbm_mcp_get_string_arg(args, "label");
    ASSERT_NOT_NULL(val);
    ASSERT_STR_EQ(val, "Function");
    free(val);

    val = cbm_mcp_get_string_arg(args, "name_pattern");
    ASSERT_NOT_NULL(val);
    ASSERT_STR_EQ(val, ".*Order.*");
    free(val);

    val = cbm_mcp_get_string_arg(args, "nonexistent");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_int_arg) {
    const char *args = "{\"limit\":10,\"offset\":5}";
    int val = cbm_mcp_get_int_arg(args, "limit", 0);
    ASSERT_EQ(val, 10);
    val = cbm_mcp_get_int_arg(args, "offset", 0);
    ASSERT_EQ(val, 5);
    val = cbm_mcp_get_int_arg(args, "missing", 42);
    ASSERT_EQ(val, 42);
    /* Upstream 65aad0ff: out-of-int-range integers return the default
     * instead of truncating: 2^32 + 1 used to read back as 1 through
     * yyjson_get_int's int cast. */
    val = cbm_mcp_get_int_arg("{\"limit\":4294967297}", "limit", 17);
    ASSERT_EQ(val, 17);
    val = cbm_mcp_get_int_arg("{\"limit\":-4294967297}", "limit", 19);
    ASSERT_EQ(val, 19);
    val = cbm_mcp_get_int_arg("{\"limit\":2147483648}", "limit", 23);
    ASSERT_EQ(val, 23);
    val = cbm_mcp_get_int_arg("{\"limit\":-9223372036854775808}", "limit", 29);
    ASSERT_EQ(val, 29);
    /* Boundary values and a negative in-range value still pass through. */
    val = cbm_mcp_get_int_arg("{\"limit\":2147483647}", "limit", 0);
    ASSERT_EQ(val, 2147483647);
    val = cbm_mcp_get_int_arg("{\"limit\":-2147483648}", "limit", 0);
    ASSERT_EQ(val, INT_MIN);
    val = cbm_mcp_get_int_arg("{\"limit\":-7}", "limit", 0);
    ASSERT_EQ(val, -7);
    PASS();
}

TEST(mcp_get_bool_arg) {
    const char *args = "{\"include_connected\":true,\"regex\":false}";
    bool val = cbm_mcp_get_bool_arg(args, "include_connected");
    ASSERT_TRUE(val);
    val = cbm_mcp_get_bool_arg(args, "regex");
    ASSERT_FALSE(val);
    val = cbm_mcp_get_bool_arg(args, "missing");
    ASSERT_FALSE(val);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SERVER HANDLE — PROTOCOL FLOW
 * ══════════════════════════════════════════════════════════════════ */

TEST(server_handle_initialize) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                   "\"params\":{\"capabilities\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":1"));
    ASSERT_NOT_NULL(strstr(resp, "code-cortex-mcp"));
    ASSERT_NOT_NULL(strstr(resp, "capabilities"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_initialized_notification) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    /* Notification has no id → no response */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    ASSERT_NULL(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_tools_list) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":2"));
    ASSERT_NOT_NULL(strstr(resp, "search_graph"));
    ASSERT_NOT_NULL(strstr(resp, "query_graph"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_unknown_method) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"unknown/method\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"error\""));
    ASSERT_NOT_NULL(strstr(resp, "-32601")); /* Method not found */
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Issue #2433 (upstream 6bc7ade1): a modern client probes server/discover
 * before initialize. The -32601 stays so it falls back; only that probe is
 * logged as info. Other unknown methods still log a warning, and initialize
 * still negotiates as before. */
enum { DISCOVER_LOG_BUF = 4096 };
static char g_discover_log[DISCOVER_LOG_BUF];
static size_t g_discover_log_len;

static void discover_capture_sink(const char *line) {
    size_t n = strlen(line);
    if (g_discover_log_len + n + 2 < sizeof(g_discover_log)) {
        memcpy(g_discover_log + g_discover_log_len, line, n);
        g_discover_log_len += n;
        g_discover_log[g_discover_log_len++] = '\n';
        g_discover_log[g_discover_log_len] = '\0';
    }
}

static void discover_log_reset(void) {
    g_discover_log_len = 0;
    g_discover_log[0] = '\0';
}

TEST(server_handle_discover_probe_logs_info) {
    CBMLogLevel prev_level = cbm_log_get_level();
    cbm_log_set_level(CBM_LOG_DEBUG);
    cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
    discover_log_reset();
    cbm_log_set_sink(discover_capture_sink);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\"}");
    bool discover_ok = resp && strstr(resp, "\"code\":-32601") && strstr(resp, "Method not found");
    bool discover_info =
        strstr(g_discover_log, "method=server/discover") && strstr(g_discover_log, "level=info") &&
        strstr(g_discover_log, "status=ok") && !strstr(g_discover_log, "level=warn") &&
        !strstr(g_discover_log, "status=error");
    free(resp);

    discover_log_reset();
    resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"unknown/method\"}");
    bool unknown_ok = resp && strstr(resp, "-32601");
    bool unknown_warn = strstr(g_discover_log, "method=unknown/method") &&
                        strstr(g_discover_log, "level=warn") &&
                        strstr(g_discover_log, "status=error");
    free(resp);

    cbm_log_set_sink(NULL);
    cbm_log_set_level(prev_level);

    resp = cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"initialize\","
                                      "\"params\":{\"protocolVersion\":\"2026-07-28\"}}");
    bool init_ok = resp && strstr(resp, "2025-11-25") && !strstr(resp, "2026-07-28");
    free(resp);
    cbm_mcp_server_free(srv);

    ASSERT_TRUE(discover_ok);
    ASSERT_TRUE(discover_info);
    ASSERT_TRUE(unknown_ok);
    ASSERT_TRUE(unknown_warn);
    ASSERT_TRUE(init_ok);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  TOOL HANDLERS (via server_handle)
 * ══════════════════════════════════════════════════════════════════ */

/* Helper: create a server with an in-memory store populated with test data */
static cbm_mcp_server_t *setup_mcp_with_data(void) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL); /* NULL = in-memory */
    return srv;
}

TEST(tool_list_projects_empty) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"list_projects\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":10"));
    /* Should return a result (possibly empty list) */
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    ASSERT_NOT_NULL(strstr(resp, "incomplete"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_graph_schema_empty) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"get_graph_schema\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_unknown_tool) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"nonexistent_tool\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return result with isError */
    ASSERT_NOT_NULL(strstr(resp, "isError"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_search_graph_basic) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    /* search_graph with no project → should work on empty store */
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_graph\","
                                   "\"arguments\":{\"label\":\"Function\",\"limit\":10}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Forward declarations for helpers defined later in this file */
static cbm_mcp_server_t *setup_snippet_server(char *tmp_dir, size_t tmp_sz);
static void cleanup_snippet_dir(const char *tmp_dir);
static char *extract_text_content(const char *mcp_result);

TEST(tool_search_graph_includes_node_properties) {
    /* search_graph results must surface each node's properties_json
     * payload so callers don't have to round-trip through get_code_snippet
     * just to read them. The setup_snippet_server inserts HandleRequest
     * with a signature/return_type/is_exported property blob; this test
     * pins that those keys reach the MCP response. */
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"label\":\"Function\","
             "\"name_pattern\":\"HandleRequest\",\"limit\":5}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    /* Properties from HandleRequest's properties_json must appear. */
    ASSERT_NOT_NULL(strstr(inner, "signature"));
    ASSERT_NOT_NULL(strstr(inner, "func HandleRequest"));
    ASSERT_NOT_NULL(strstr(inner, "is_exported"));
    free(inner);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* A search listing cuts each signature to 300 bytes on a UTF-8 boundary and
 * flags it (fastapi's Annotated[..., Doc("""...""")] parameter lists made a
 * label listing 2.4x larger once 5992ea61 stopped squeezing signatures out of
 * the stored properties). A short signature stays whole and unflagged, and
 * get_code_snippet still returns the whole signature. Byte 300 is the second
 * byte of a two-byte character, so the cut backs off to 299. */
TEST(tool_search_graph_caps_long_signatures) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    std::string sig = "(" + std::string(298, 'a');
    sig += "\xc3\xa9"; /* U+00E9 at bytes 299-300 */
    sig += std::string(200, 'b');
    sig += "SIG_TAIL)";
    std::string props = "{\"signature\":\"" + sig + "\"}";
    cbm_node_t n = {0};
    n.project = "test-project";
    n.label = "Function";
    n.name = "LongSigned";
    n.qualified_name = "test-project.cmd.server.main.LongSigned";
    n.file_path = "main.go";
    n.start_line = 3;
    n.end_line = 5;
    n.properties_json = props.c_str();
    ASSERT_GT(cbm_store_upsert_node(cbm_mcp_server_store(srv), &n), 0);
    cbm_node_t s = {0};
    s.project = "test-project";
    s.label = "Function";
    s.name = "ShortSigned";
    s.qualified_name = "test-project.cmd.server.main.ShortSigned";
    s.file_path = "main.go";
    s.start_line = 7;
    s.end_line = 8;
    s.properties_json = "{\"signature\":\"(x int) error\"}";
    ASSERT_GT(cbm_store_upsert_node(cbm_mcp_server_store(srv), &s), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":45,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"name_pattern\":\"LongSigned\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    std::string cut = "\"signature\":\"(" + std::string(298, 'a') + "\"";
    ASSERT_NOT_NULL(strstr(inner, cut.c_str()));
    ASSERT_NOT_NULL(strstr(inner, "\"signature_truncated\":true"));
    ASSERT_NULL(strstr(inner, "SIG_TAIL"));
    free(inner);
    free(resp);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":46,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"name_pattern\":\"ShortSigned\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"signature\":\"(x int) error\""));
    ASSERT_NULL(strstr(inner, "signature_truncated"));
    free(inner);
    free(resp);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":47,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"get_code_snippet\",\"arguments\":{\"project\":\"test-project\","
             "\"qualified_name\":\"test-project.cmd.server.main.LongSigned\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "SIG_TAIL"));
    ASSERT_NULL(strstr(inner, "signature_truncated"));
    free(inner);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* A search listing cuts each docstring to 500 bytes on a UTF-8 boundary and
 * flags it; get_code_snippet still returns the whole comment. Byte 500 here is
 * the second byte of a two-byte character, so the cut backs off to 499. */
TEST(tool_search_graph_caps_long_docstrings) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    std::string doc(499, 'a');
    doc += "\xc3\xa9"; /* U+00E9 at bytes 499-500 */
    doc += std::string(300, 'b');
    doc += "TAIL_MARK";
    std::string props = "{\"docstring\":\"" + doc + "\"}";
    cbm_node_t n = {0};
    n.project = "test-project";
    n.label = "Function";
    n.name = "LongDocumented";
    n.qualified_name = "test-project.cmd.server.main.LongDocumented";
    n.file_path = "main.go";
    n.start_line = 3;
    n.end_line = 5;
    n.properties_json = props.c_str();
    ASSERT_GT(cbm_store_upsert_node(cbm_mcp_server_store(srv), &n), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":43,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"name_pattern\":\"LongDocumented\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    std::string cut = "\"docstring\":\"" + std::string(499, 'a') + "\"";
    ASSERT_NOT_NULL(strstr(inner, cut.c_str()));
    ASSERT_NOT_NULL(strstr(inner, "\"docstring_truncated\":true"));
    ASSERT_NULL(strstr(inner, "TAIL_MARK"));
    free(inner);
    free(resp);

    resp = cbm_mcp_server_handle(
        srv,
        "{\"jsonrpc\":\"2.0\",\"id\":44,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"get_code_snippet\",\"arguments\":{\"project\":\"test-project\","
        "\"qualified_name\":\"test-project.cmd.server.main.LongDocumented\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "TAIL_MARK"));
    ASSERT_NULL(strstr(inner, "docstring_truncated"));
    free(inner);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_query_graph_basic) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"query_graph\","
             "\"arguments\":{\"query\":\"MATCH (f:Function) RETURN f.name\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_index_status_no_project) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_status\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return error or empty status */
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_index_status_includes_git_metadata) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_status\","
                                   "\"arguments\":{\"project\":\"test-project\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"root_path\""));
    ASSERT_NOT_NULL(strstr(inner, "\"git\""));
    ASSERT_NOT_NULL(strstr(inner, "\"is_git\":false"));
    ASSERT_NOT_NULL(strstr(inner, "\"root_exists\":true"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* #2012: a COUNT(*) that cannot be read must not be reported as an empty
 * project. Dropping the tables after the first call makes the count read fail
 * deterministically. Ported from DeusData/codebase-memory-mcp@73c509f4. */
TEST(tool_index_status_reports_an_unreadable_count_as_an_error) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);

    /* First call: a healthy project, and it caches the count statements. */
    char *response = cbm_mcp_handle_tool(srv, "index_status", "{\"project\":\"test-project\"}");
    char *inner = response ? extract_text_content(response) : NULL;
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "status")), "ready");
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    /* Other cached statements of the first call may still sit on a row and
     * hold a read on the tables, which makes DROP TABLE fail with
     * SQLITE_LOCKED. Reset them (they stay cached), then drop. */
    sqlite3 *raw = cbm_store_get_db(store);
    ASSERT_NOT_NULL(raw);
    for (sqlite3_stmt *st = sqlite3_next_stmt(raw, NULL); st; st = sqlite3_next_stmt(raw, st)) {
        sqlite3_reset(st);
    }
    ASSERT_EQ(cbm_store_exec(store, "DROP TABLE edges;"), 0);
    ASSERT_EQ(cbm_store_exec(store, "DROP TABLE nodes;"), 0);

    response = cbm_mcp_handle_tool(srv, "index_status", "{\"project\":\"test-project\"}");
    inner = response ? extract_text_content(response) : NULL;
    ASSERT_NOT_NULL(inner);
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);

    /* Not "empty": that is the false all-clear the issue is about. */
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "status")), "error");
    /* A failed read is not a count, so no negative number reaches the caller. */
    ASSERT_TRUE(yyjson_get_int(yyjson_obj_get(root, "nodes")) >= 0);
    ASSERT_TRUE(yyjson_get_int(yyjson_obj_get(root, "edges")) >= 0);
    const char *hint = yyjson_get_str(yyjson_obj_get(root, "hint"));
    ASSERT_NOT_NULL(hint);
    ASSERT_NOT_NULL(strstr(hint, "could not be read"));
    ASSERT_TRUE(strstr(hint, "Project is empty") == NULL);

    yyjson_doc_free(doc);
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  TOOL HANDLERS WITH DATA
 * ══════════════════════════════════════════════════════════════════ */

TEST(tool_trace_call_path_not_found) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"trace_call_path\","
                                   "\"arguments\":{\"function_name\":\"NonExistent\","
                                   "\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return error about project not found */
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_missing_function_name) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"trace_call_path\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_delete_project_not_found) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"delete_project\","
                                   "\"arguments\":{\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not_found"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_architecture_empty) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"get_architecture\","
                                   "\"arguments\":{\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    /* No store for nonexistent project — should return project error */
    ASSERT_TRUE(strstr(resp, "not found") || strstr(resp, "not indexed"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Regression for #281: handle_get_architecture must actually call
 * cbm_store_get_architecture and surface its sections. Before the fix
 * only label/edge histograms were emitted regardless of which aspects
 * were requested. The store-side arch_entry_points query reads
 * properties.is_entry_point on Function nodes, so we tag one node and
 * assert the resulting JSON surfaces an "entry_points" array containing
 * the tagged function — which is impossible without the wiring. */
TEST(tool_get_architecture_emits_populated_sections) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);

    const char *proj = "arch-test";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/arch-test");

    cbm_node_t main_fn = {0};
    main_fn.project = proj;
    main_fn.label = "Function";
    main_fn.name = "main";
    main_fn.qualified_name = "arch-test.cmd.main";
    main_fn.file_path = "cmd/main.go";
    main_fn.start_line = 1;
    main_fn.end_line = 3;
    main_fn.properties_json = "{\"is_entry_point\":true}";
    ASSERT_GT(cbm_store_upsert_node(st, &main_fn), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":91,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"get_architecture\","
             "\"arguments\":{\"project\":\"arch-test\",\"aspects\":[\"all\"]}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);

    /* The handler always emits node/edge counts and schema histograms;
     * those existed before #281. The "entry_points" array only appears
     * when cbm_store_get_architecture is actually called and its result
     * is serialized — which is exactly what #281 wires up. */
    ASSERT_NOT_NULL(strstr(inner, "\"entry_points\""));
    ASSERT_NOT_NULL(strstr(inner, "main"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_query_graph_missing_query) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":23,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"query_graph\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return error about missing query */
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  PIPELINE-DEPENDENT TOOL HANDLERS
 * ══════════════════════════════════════════════════════════════════ */

TEST(tool_index_repository_missing_path) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_repository\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_code_snippet_missing_qn) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"get_code_snippet\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Upstream 322f2f9a: a File node has no line range, and its snippet stopped at
 * line 51 without a word. The whole file comes back; a cut is always flagged
 * and end_line is the last line that is there. */
TEST(tool_get_code_snippet_reads_a_whole_file) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const struct {
        const char *file;
        int lines;
        int width; /* bytes per line, newline included */
        int want_lines;
        bool clipped;
    } cases[] = {
        {"short.txt", 102, 10, 102, false}, {"full.txt", 500, 10, 500, false},
        {"long.txt", 501, 10, 500, true},   {"wide.txt", 100, 1000, 65, true},
        {"one.txt", 1, 100001, 1, true},    {"empty.txt", 0, 10, 1, false},
    };
    for (const auto &c : cases) {
        char path[512];
        snprintf(path, sizeof(path), "%s/project/%s", tmp, c.file);
        FILE *fp = fopen(path, "wb");
        ASSERT_NOT_NULL(fp);
        /* An odd width puts the byte cut inside a two-byte character. */
        std::string line = c.width % 2 ? "x" : "";
        while ((int)line.size() + 2 < c.width) {
            line += "\xC3\xA9";
        }
        line.resize((size_t)c.width - 1, 'z');
        line += "\n";
        for (int i = 0; i < c.lines; i++) {
            fputs(line.c_str(), fp);
        }
        fclose(fp);
        std::string qn = std::string("test-project.") + c.file + ".__file__";
        cbm_node_t n = {.project = "test-project",
                        .label = "File",
                        .name = c.file,
                        .qualified_name = qn.c_str(),
                        .file_path = c.file};
        ASSERT_GT(cbm_store_upsert_node(st, &n), 0);

        std::string args =
            "{\"project\":\"test-project\",\"qualified_name\":\"" + qn + "\"}";
        char *resp = cbm_mcp_handle_tool(srv, "get_code_snippet", args.c_str());
        ASSERT_NOT_NULL(resp);
        char *inner = extract_text_content(resp);
        free(resp);
        ASSERT_NOT_NULL(inner);
        yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        const char *source = yyjson_get_str(yyjson_obj_get(root, "source"));
        ASSERT_NOT_NULL(source);
        ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "end_line")), c.want_lines);
        ASSERT_EQ(yyjson_is_true(yyjson_obj_get(root, "source_clipped")), c.clipped);
        ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "clipped_at_lines")),
                  c.clipped ? c.want_lines : 0);
        ASSERT_NULL(strstr(source, "\xEF\xBF\xBD")); /* no torn character */
        if (c.lines > 1) {
            ASSERT_EQ(std::count(source, source + strlen(source), '\n'), c.want_lines);
        } else if (c.lines == 1) {
            ASSERT_GT(strlen(source), 65000);
            ASSERT_LTE(strlen(source), 65536);
        }
        yyjson_doc_free(doc);
        free(inner);
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_get_code_snippet_not_found) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":32,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"get_code_snippet\","
                                   "\"arguments\":{\"qualified_name\":\"nonexistent.func\","
                                   "\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_search_code_missing_pattern) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":33,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_code\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_search_code_no_project) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":34,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_code\","
                                   "\"arguments\":{\"pattern\":\"func main\","
                                   "\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    /* No project indexed → error */
    ASSERT_TRUE(strstr(resp, "not found") || strstr(resp, "not indexed") ||
                strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(search_code_multi_word) {
    char tmp[512];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* Multi-word query "HandleRequest error" — should find the line
     * "func HandleRequest() error {" via regex conversion. */
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":90,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_code\","
             "\"arguments\":{\"pattern\":\"HandleRequest error\","
             "\"project\":\"test-project\"}}}");

    char *resp = cbm_mcp_server_handle(srv, req);
    ASSERT_NOT_NULL(resp);
    /* Should find at least one result (not zero) */
    ASSERT_TRUE(strstr(resp, "HandleRequest") != NULL);
    /* Should NOT contain an error about "not found" */
    ASSERT_TRUE(strstr(resp, "\"isError\":true") == NULL);
    free(resp);

    cleanup_snippet_dir(tmp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* NOTE: upstream's search_code_invalid_regex_errors_issue283 test is omitted in
 * this fork — the corresponding up-front cbm_regcomp validation is not ported
 * (std::regex::extended is stricter than the grep dialect actually used). See
 * UPSTREAM_SYNC.md. */

/* issue #282: a literal '|' under regex=false is a silent 0-match trap. It must
 * now be surfaced as a warning (and the result carries elapsed_ms). */
TEST(search_code_literal_pipe_warns_issue282) {
    char tmp[512];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":93,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_code\","
                                   "\"arguments\":{\"pattern\":\"HandleRequest|Nope\","
                                   "\"regex\":false,\"project\":\"test-project\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "warnings"));   /* surfaced, not silent */
    ASSERT_NOT_NULL(strstr(resp, "regex=true")); /* the hint names the fix */
    ASSERT_NOT_NULL(strstr(resp, "elapsed_ms")); /* timing is reported */
    free(resp);

    cleanup_snippet_dir(tmp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* issue #272: '&' in a path / file_pattern is neutralised by the command's
 * quoting and must no longer be rejected as "invalid characters". */
TEST(search_code_ampersand_accepted_issue272) {
    char tmp[512];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":94,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_code\","
                                   "\"arguments\":{\"pattern\":\"HandleRequest\","
                                   "\"file_pattern\":\"*R&D*.go\",\"project\":\"test-project\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(strstr(resp, "invalid characters") == NULL);
    free(resp);

    cleanup_snippet_dir(tmp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* A tab between the words is whitespace like a space: "a\t\tb" -> a.*b. */
TEST(search_code_tab_separated_words) {
    char tmp[512];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_handle_tool(
        srv, "search_code",
        "{\"pattern\":\"HandleRequest\\t\\terror\",\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "main.go"));
    ASSERT_NULL(strstr(resp, "\"isError\":true"));
    free(resp);
    cleanup_snippet_dir(tmp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Upstream #3151: index_repository accepts any directory name, but search_code
 * refused every search of a project whose root holds a shell metacharacter.
 * Both POSIX scans must find the match -- the in-process one of an indexed
 * project and the recursive grep of one without File nodes -- and the grep
 * command must hand the root to the shell as one literal word: the name below
 * would otherwise create files. */
TEST(search_code_root_path_is_shell_literal_issue3151) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows keeps the metacharacter check on the project root");
#else
    char *made = th_mktempdir("cbm_search_root");
    ASSERT_NOT_NULL(made);
    std::string base = made;
    std::string marker = base + "/injected";
    /* '$', a quote that closes the shell word, ';', backticks, '|' and '"'. */
    std::string tmp = base + "/repo$cash';touch injected;'`touch injected`$(touch injected)|\"x";
    std::string source = tmp + "/main.c";
    ASSERT_EQ(th_write_file(source.c_str(), "int DOLLAR_ROOT_NEEDLE = 1;\n"), 0);
    char cwd[CBM_SZ_4K];
    ASSERT_NOT_NULL(getcwd(cwd, sizeof(cwd)));
    ASSERT_EQ(chdir(base.c_str()), 0);

    static const char *const projects[] = {"dollar-unscoped", "dollar-scoped"};
    bool found[2] = {false, false};
    for (int i = 0; i < 2; i++) {
        cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
        cbm_store_t *store = cbm_mcp_server_store(srv);
        cbm_mcp_server_set_project(srv, projects[i]);
        bool ready = cbm_store_upsert_project(store, projects[i], tmp.c_str()) == CBM_STORE_OK;
        if (i == 1) {
            cbm_node_t file = {};
            file.project = projects[i];
            file.label = "File";
            file.name = "main.c";
            file.qualified_name = "dollar-scoped.main.c";
            file.file_path = "main.c";
            ready = ready && cbm_store_upsert_node(store, &file) > 0;
        }
        std::string req = std::string("{\"pattern\":\"DOLLAR_ROOT_NEEDLE\",\"project\":\"") +
                          projects[i] + "\"}";
        char *response = cbm_mcp_handle_tool(srv, "search_code", req.c_str());
        found[i] = ready && response && !strstr(response, "\"isError\":true") &&
                   strstr(response, "main.c");
        free(response);
        cbm_mcp_server_free(srv);
    }
    bool injected = cbm_file_exists(marker.c_str());
    int back = chdir(cwd);
    th_rmtree(base.c_str());
    ASSERT_EQ(back, 0);
    ASSERT_FALSE(injected);
    ASSERT_TRUE(found[0]);
    ASSERT_TRUE(found[1]);
    PASS();
#endif
}

TEST(tool_detect_changes_no_project) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":35,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"detect_changes\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "missing required argument: project"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Regression test for issue #1363: detect_changes seeded every definition in
 * a changed file instead of just the ones whose line range overlaps the diff
 * hunk. cbm_detect_node_in_hunks is the overlap primitive; this exercises it
 * directly, independent of the git/subprocess/index plumbing around it. */
TEST(detect_changes_node_in_hunks_overlap_issue1363) {
    cbm_changed_hunk_t hunks[2] = {
        {"pkg/mod.py", 10, 12},
        {"pkg/other.py", 1, 1},
    };

    cbm_node_t inside = {};
    inside.start_line = 8;
    inside.end_line = 15;
    ASSERT(cbm_detect_node_in_hunks(&inside, hunks, 2, "pkg/mod.py"));

    cbm_node_t exact = {};
    exact.start_line = 10;
    exact.end_line = 12;
    ASSERT(cbm_detect_node_in_hunks(&exact, hunks, 2, "pkg/mod.py"));

    cbm_node_t touches_edge = {};
    touches_edge.start_line = 12;
    touches_edge.end_line = 20;
    ASSERT(cbm_detect_node_in_hunks(&touches_edge, hunks, 2, "pkg/mod.py"));

    cbm_node_t before = {};
    before.start_line = 1;
    before.end_line = 9;
    ASSERT(!cbm_detect_node_in_hunks(&before, hunks, 2, "pkg/mod.py"));

    cbm_node_t after = {};
    after.start_line = 13;
    after.end_line = 20;
    ASSERT(!cbm_detect_node_in_hunks(&after, hunks, 2, "pkg/mod.py"));

    /* Same line range, different file — must not match. */
    cbm_node_t wrong_file = {};
    wrong_file.start_line = 10;
    wrong_file.end_line = 12;
    ASSERT(!cbm_detect_node_in_hunks(&wrong_file, hunks, 2, "pkg/unrelated.py"));

    PASS();
}

/* `git -C` with double quotes, not `cd '<dir>' &&`: single quotes are not
 * quoting characters for cmd.exe, and identity/branch/signing come from -c so
 * the fixture does not depend on the machine's global git config. */
#define DC1363_GITCFG \
    "-c user.name=t -c user.email=t@t.io -c init.defaultBranch=main -c commit.gpgsign=false"

static int dc1363_git_init(const char *repo) {
    char cmd[1200];
    const char *steps[] = {"init -q", "add -A", "commit -q -m init"};
    for (size_t s = 0; s < sizeof(steps) / sizeof(steps[0]); s++) {
        snprintf(cmd, sizeof(cmd), "git -C \"%s\" " DC1363_GITCFG " %s", repo, steps[s]);
        if (system(cmd) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Upstream #3466: detect_changes only reads. A tracked file whose mtime alone
 * changed made its worktree `git diff` refresh and rewrite .git/index, and is
 * not a change. A path git quotes (a space, a non-ASCII byte) is reported as
 * the file system spells it, once. */
TEST(detect_changes_does_not_rewrite_git_index_issue3466) {
    char *made = th_mktempdir("cbm-detect-no-index-write");
    ASSERT_NOT_NULL(made);
    std::string repo = made;
    std::string src = repo + "/mod.py";
    std::string spaced = repo + "/caf\xc3\xa9 one.py";
    const char *orig = "def foo():\n    return 1\n\ndef bar():\n    return 2\n";
    ASSERT_EQ(th_write_file(src.c_str(), orig), 0);
    ASSERT_EQ(th_write_file(spaced.c_str(), "def spaced():\n    return 1\n"), 0);
    if (dc1363_git_init(repo.c_str()) != 0) {
        th_rmtree(repo.c_str());
        FAIL("git fixture setup failed");
    }
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_handle_tool(
        srv, "index_repository", ("{\"repo_path\":\"" + repo + "\",\"mode\":\"full\"}").c_str());
    ASSERT_NOT_NULL(resp);
    free(resp);

    std::string git_index = repo + "/.git/index";
    auto stamp = [&git_index]() {
        cbm_stat_t st = {};
        return cbm_stat(git_index.c_str(), &st) == 0
                   ? std::pair<long long, long long>(st.st_ino, st.st_mtime)
                   : std::pair<long long, long long>(-1, -1);
    };
    auto before = stamp();
    ASSERT_TRUE(before.second > 0);
    /* The same content, written a second later: stat-dirty only. */
    cbm_usleep(1100000);
    ASSERT_EQ(th_write_file(src.c_str(), orig), 0);

    char *project = cbm_project_name_from_path(repo.c_str());
    ASSERT_NOT_NULL(project);
    std::string args = std::string("{\"project\":\"") + project + "\",\"depth\":1}";
    free(project);
    char *clean = cbm_mcp_handle_tool(srv, "detect_changes", args.c_str());
    auto after_clean = stamp();
    ASSERT_EQ(th_write_file(src.c_str(), "def foo():\n    return 9\n\ndef bar():\n    return 2\n"),
              0);
    ASSERT_EQ(th_write_file(spaced.c_str(), "def spaced():\n    return 2\n"), 0);
    char *edited = cbm_mcp_handle_tool(srv, "detect_changes", args.c_str());
    auto after_edit = stamp();
    bool clean_ok = clean && strstr(clean, "\"changed_count\":0");
    /* foo and spaced, not bar: the hunk diff still scopes the seeds. */
    bool edited_ok = edited && strstr(edited, "\"changed_count\":2") &&
                     strstr(edited, "\"caf\xc3\xa9 one.py\"") && strstr(edited, "\"mod.py\"") &&
                     strstr(edited, "\"seed_count\":2");
    if (!clean_ok || !edited_ok) {
        fprintf(stderr, "  clean: %s\n  edited: %s\n", clean ? clean : "", edited ? edited : "");
    }
    free(clean);
    free(edited);
    cbm_mcp_server_free(srv);
    th_rmtree(repo.c_str());
    ASSERT_TRUE(clean_ok);
    ASSERT_TRUE(edited_ok);
    ASSERT_TRUE(before == after_clean);
    ASSERT_TRUE(before == after_edit);
    PASS();
}

/* End-to-end regression test for issue #1363: a same-line-count edit inside
 * one function must seed only that function, not every definition in the
 * file. A flat file with two independent top-level functions (no enclosing
 * class) makes this unambiguous — before the fix, editing foo() also seeded
 * bar() because seeding was scoped to the whole changed file.
 *
 * Asserted against this fork's JSON detect_changes response ("seed_count"),
 * not upstream's tree-format "seed_symbols: N" text, which this fork does not
 * carry. */
TEST(detect_changes_seeds_only_touched_symbol_issue1363) {
    char *tmp = th_mktempdir("cbm-detect-seed-scope");
    ASSERT_NOT_NULL(tmp);
    char repo[512];
    snprintf(repo, sizeof(repo), "%s", tmp);

    char src[600];
    snprintf(src, sizeof(src), "%s/mod.py", repo);
    ASSERT_EQ(th_write_file(src, "def foo():\n"
                                 "    x = 1\n"
                                 "    return x\n"
                                 "\n"
                                 "\n"
                                 "def bar():\n"
                                 "    y = 2\n"
                                 "    return y\n"),
              0);

    if (dc1363_git_init(repo) != 0) {
        th_rmtree(repo);
        FAIL("git fixture setup failed");
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char idx_args[700];
    snprintf(idx_args, sizeof(idx_args), "{\"repo_path\":\"%s\",\"mode\":\"full\"}", repo);
    char *idx_resp = cbm_mcp_handle_tool(srv, "index_repository", idx_args);
    ASSERT_NOT_NULL(idx_resp);
    free(idx_resp);

    /* Same-line-count in-place edit inside foo() only; bar() is untouched. */
    ASSERT_EQ(th_write_file(src, "def foo():\n"
                                 "    x = 11\n"
                                 "    return x\n"
                                 "\n"
                                 "\n"
                                 "def bar():\n"
                                 "    y = 2\n"
                                 "    return y\n"),
              0);

    char *project = cbm_project_name_from_path(repo);
    ASSERT_NOT_NULL(project);
    char dc_args[700];
    snprintf(dc_args, sizeof(dc_args), "{\"project\":\"%s\",\"depth\":1}", project);
    char *dc_resp = cbm_mcp_handle_tool(srv, "detect_changes", dc_args);
    ASSERT_NOT_NULL(dc_resp);
    /* Before the fix this was 2 — editing foo() also seeded bar(). */
    ASSERT_NOT_NULL(strstr(dc_resp, "\"seed_count\":1"));

    free(dc_resp);
    free(project);
    cbm_mcp_server_free(srv);
    th_rmtree(repo);
    PASS();
}

/* Recall guard for the zero-overlap case (#1363 review): an import-only edit
 * changes lines that lie outside every definition's range. Scoping alone would
 * drop the file from the seed set — worse recall than the whole-file behavior
 * being replaced — so detect_collect_seeds falls back to whole-file seeding
 * when a changed file has hunks but no definition overlapping any of them. */
TEST(detect_changes_zero_overlap_falls_back_issue1363) {
    char *tmp = th_mktempdir("cbm-detect-zero-overlap");
    ASSERT_NOT_NULL(tmp);
    char repo[512];
    snprintf(repo, sizeof(repo), "%s", tmp);

    char src[600];
    snprintf(src, sizeof(src), "%s/mod.py", repo);
    /* Import on line 1 sits above both definitions. */
    ASSERT_EQ(th_write_file(src, "import os\n"
                                 "\n"
                                 "\n"
                                 "def foo():\n"
                                 "    return 1\n"
                                 "\n"
                                 "\n"
                                 "def bar():\n"
                                 "    return 2\n"),
              0);

    if (dc1363_git_init(repo) != 0) {
        th_rmtree(repo);
        FAIL("git fixture setup failed");
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char idx_args[700];
    snprintf(idx_args, sizeof(idx_args), "{\"repo_path\":\"%s\",\"mode\":\"full\"}", repo);
    char *idx_resp = cbm_mcp_handle_tool(srv, "index_repository", idx_args);
    ASSERT_NOT_NULL(idx_resp);
    free(idx_resp);

    /* Edit ONLY the import line — outside every definition's line range. */
    ASSERT_EQ(th_write_file(src, "import os, sys\n"
                                 "\n"
                                 "\n"
                                 "def foo():\n"
                                 "    return 1\n"
                                 "\n"
                                 "\n"
                                 "def bar():\n"
                                 "    return 2\n"),
              0);

    char *project = cbm_project_name_from_path(repo);
    ASSERT_NOT_NULL(project);
    char dc_args[700];
    snprintf(dc_args, sizeof(dc_args), "{\"project\":\"%s\",\"depth\":1}", project);
    char *dc_resp = cbm_mcp_handle_tool(srv, "detect_changes", dc_args);
    ASSERT_NOT_NULL(dc_resp);
    /* Both definitions must survive: zero overlaps means no scoping for this
     * file, not an empty seed set. */
    ASSERT_NOT_NULL(strstr(dc_resp, "\"seed_count\":2"));

    free(dc_resp);
    free(project);
    cbm_mcp_server_free(srv);
    th_rmtree(repo);
    PASS();
}

/* Shared by the #1951 and #1357 fixtures: one git command line in `repo` with
 * identity and signing pinned so the machine's global config never matters. */
static int dc_git(const char *repo, const char *args) {
    char cmd[CBM_SZ_4K];
    snprintf(cmd, sizeof(cmd),
             "git -C \"%s\" -c user.name=cbm-test -c user.email=cbm-test@example.invalid "
             "-c commit.gpgsign=false %s",
             repo, args);
    return system(cmd);
}

/* Upstream #1951: the indexed project root is a SUBDIRECTORY of a normal Git
 * repository. Git reports changed paths relative to the Git root
 * ("game/src/math.c"), graph file_paths are relative to the project root
 * ("src/math.c"). detect_changes must translate Git-root paths into the
 * project's coordinates (diff, hunk and status records alike) and leave
 * changes outside the project out, or the seed lookup finds nothing. */
TEST(detect_changes_subdirectory_project_translates_git_root_paths_issue1951) {
    char *tmp = th_mktempdir("cbm-detect-subdir");
    ASSERT_NOT_NULL(tmp);
    char repo[CBM_SZ_1K];
    snprintf(repo, sizeof(repo), "%s", tmp);
    char cache[CBM_SZ_1K];
    snprintf(cache, sizeof(cache), "%s/cache", repo);
    ASSERT_EQ(th_mkdir_p(cache), 0);
    char project_root[CBM_SZ_1K];
    snprintf(project_root, sizeof(project_root), "%s/game", repo);
    char math_source[CBM_SZ_1K];
    snprintf(math_source, sizeof(math_source), "%s/src/math.c", project_root);
    ASSERT_EQ(th_write_file(math_source, "int add_one(int x) { return x + 1; }\n"
                                         "int untouched(void) { return 0; }\n"),
              0);
    char use_source[CBM_SZ_1K];
    snprintf(use_source, sizeof(use_source), "%s/src/use.c", project_root);
    ASSERT_EQ(
        th_write_file(use_source, "int add_one(int x);\nint use_it(void) { return add_one(4); }\n"),
        0);
    char outside_source[CBM_SZ_1K];
    snprintf(outside_source, sizeof(outside_source), "%s/outside.c", repo);
    ASSERT_EQ(th_write_file(outside_source, "int outside(void) { return 0; }\n"), 0);
    if (dc_git(repo, "init -q") != 0 || dc_git(repo, "add game outside.c") != 0 ||
        dc_git(repo, "commit -q -m fixture") != 0) {
        th_rmtree(repo);
        FAIL("git fixture setup failed");
    }

    /* Worktree edits: a tracked change inside the project (diff + hunk path),
     * an untracked file inside it (status path) and a change outside it. */
    ASSERT_EQ(th_write_file(math_source, "int add_one(int x) { return x + 2; }\n"
                                         "int untouched(void) { return 0; }\n"),
              0);
    char fresh_source[CBM_SZ_1K];
    snprintf(fresh_source, sizeof(fresh_source), "%s/src/fresh.c", project_root);
    ASSERT_EQ(th_write_file(fresh_source, "int fresh(void) { return 1; }\n"), 0);
    ASSERT_EQ(th_write_file(outside_source, "int outside(void) { return 1; }\n"), 0);

    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    ASSERT_EQ(cbm_setenv("CBM_CACHE_DIR", cache, 1), 0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "detect-subdir-project";
    ASSERT_EQ(cbm_store_upsert_project(store, project, project_root), CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, project);

    cbm_node_t seed = {};
    seed.project = project;
    seed.label = "Function";
    seed.name = "add_one";
    seed.qualified_name = "fixture.src.math.add_one";
    seed.file_path = "src/math.c";
    seed.start_line = 1;
    seed.end_line = 1;
    int64_t seed_id = cbm_store_upsert_node(store, &seed);
    ASSERT_GT(seed_id, 0);
    /* Same file, untouched line: only hunk scoping (project-relative hunk
     * paths) keeps it out of the seeds; whole-file fallback would add it. */
    cbm_node_t untouched = seed;
    untouched.name = "untouched";
    untouched.qualified_name = "fixture.src.math.untouched";
    untouched.start_line = 2;
    untouched.end_line = 2;
    ASSERT_GT(cbm_store_upsert_node(store, &untouched), 0);
    cbm_node_t caller = seed;
    caller.name = "use_it";
    caller.qualified_name = "fixture.src.use.use_it";
    caller.file_path = "src/use.c";
    caller.start_line = 2;
    caller.end_line = 2;
    int64_t caller_id = cbm_store_upsert_node(store, &caller);
    ASSERT_GT(caller_id, 0);
    cbm_edge_t edge = {};
    edge.project = project;
    edge.source_id = caller_id;
    edge.target_id = seed_id;
    edge.type = "CALLS";
    ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);

    char *response = cbm_mcp_handle_tool(srv, "detect_changes",
                                         "{\"project\":\"detect-subdir-project\",\"base_branch\":"
                                         "\"HEAD\",\"scope\":\"impact\",\"depth\":2}");
    char *inner = extract_text_content(response);
    yyjson_doc *doc = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *changed_files = root ? yyjson_obj_get(root, "changed_files") : NULL;
    yyjson_val *first_path = changed_files ? yyjson_arr_get(changed_files, 0) : NULL;
    yyjson_val *second_path = changed_files ? yyjson_arr_get(changed_files, 1) : NULL;
    yyjson_val *impacted = root ? yyjson_obj_get(root, "impacted_symbols") : NULL;
    yyjson_val *first_impact = impacted ? yyjson_arr_get(impacted, 0) : NULL;
    /* The fork does not order changed_files; accept either order. */
    const char *first = first_path ? yyjson_get_str(first_path) : NULL;
    const char *second = second_path ? yyjson_get_str(second_path) : NULL;
    bool project_relative_paths =
        root && yyjson_get_int(yyjson_obj_get(root, "changed_count")) == 2 && first && second &&
        ((strcmp(first, "src/fresh.c") == 0 && strcmp(second, "src/math.c") == 0) ||
         (strcmp(first, "src/math.c") == 0 && strcmp(second, "src/fresh.c") == 0));
    bool seed_found = root && yyjson_get_int(yyjson_obj_get(root, "seed_count")) == 1;
    const char *impact_qn =
        first_impact ? yyjson_get_str(yyjson_obj_get(first_impact, "qualified_name")) : NULL;
    bool impact_found = impact_qn && strcmp(impact_qn, "fixture.src.use.use_it") == 0;
    if (!project_relative_paths || !seed_found || !impact_found) {
        fprintf(stderr, "  issue1951 response: %s\n", inner ? inner : "(null)");
    }

    yyjson_doc_free(doc);
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(repo);

    ASSERT_TRUE(project_relative_paths);
    ASSERT_TRUE(seed_found);
    ASSERT_TRUE(impact_found);
    PASS();
}

/* Upstream #1357: detect_changes without base_branch must diff against the
 * repository's default branch, not a literal "main". Each fixture is a real
 * git repository: a base commit on the default branch, then a feature branch
 * with one committed file, so the correct base yields exactly that file. */
typedef struct {
    char base[CBM_SZ_256];
    char hint[CBM_SZ_1K];
    bool feature_listed;
} detect_default_base_probe_t;

static bool detect_default_base_run(const char *default_branch, bool set_origin_head,
                                    const char *base_arg, detect_default_base_probe_t *probe) {
    memset(probe, 0, sizeof(*probe));
    char *tmp = th_mktempdir("cbm-detect-default");
    if (!tmp) {
        return false;
    }
    char repo[CBM_SZ_1K];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    char cache[CBM_SZ_1K];
    snprintf(cache, sizeof(cache), "%s/cache", tmp);
    char base_file[CBM_SZ_1K];
    char feature_file[CBM_SZ_1K];
    snprintf(base_file, sizeof(base_file), "%s/base.c", repo);
    snprintf(feature_file, sizeof(feature_file), "%s/feature.c", repo);
    char args[CBM_SZ_1K];
    bool ok = th_mkdir_p(repo) == 0 && th_mkdir_p(cache) == 0 && dc_git(repo, "init -q") == 0;
    snprintf(args, sizeof(args), "symbolic-ref HEAD refs/heads/%s", default_branch);
    ok = ok && dc_git(repo, args) == 0 && th_write_file(base_file, "int base_value = 1;\n") == 0 &&
         dc_git(repo, "add base.c") == 0 && dc_git(repo, "commit -q -m base") == 0;
    if (ok && set_origin_head) {
        snprintf(args, sizeof(args), "update-ref refs/remotes/origin/%s HEAD", default_branch);
        ok = dc_git(repo, args) == 0;
        snprintf(args, sizeof(args), "symbolic-ref refs/remotes/origin/HEAD refs/remotes/origin/%s",
                 default_branch);
        ok = ok && dc_git(repo, args) == 0;
    }
    ok = ok && dc_git(repo, "checkout -q -b feature") == 0 &&
         th_write_file(feature_file, "int feature_value = 2;\n") == 0 &&
         dc_git(repo, "add feature.c") == 0 && dc_git(repo, "commit -q -m feature") == 0;

    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    ok = ok && cbm_setenv("CBM_CACHE_DIR", cache, 1) == 0;
    cbm_mcp_server_t *srv = ok ? cbm_mcp_server_new(NULL) : NULL;
    cbm_store_t *store = srv ? cbm_mcp_server_store(srv) : NULL;
    const char *project = "detect-default-base-project";
    ok = store && cbm_store_upsert_project(store, project, repo) == CBM_STORE_OK;
    if (base_arg) {
        snprintf(args, sizeof(args),
                 "{\"project\":\"%s\",\"base_branch\":\"%s\",\"scope\":\"files\"}", project,
                 base_arg);
    } else {
        snprintf(args, sizeof(args), "{\"project\":\"%s\",\"scope\":\"files\"}", project);
    }
    if (ok) {
        cbm_mcp_server_set_project(srv, project);
    }
    char *response = ok ? cbm_mcp_handle_tool(srv, "detect_changes", args) : NULL;
    char *inner = response ? extract_text_content(response) : NULL;
    yyjson_doc *doc = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    const char *base = root ? yyjson_get_str(yyjson_obj_get(root, "base")) : NULL;
    if (base) {
        snprintf(probe->base, sizeof(probe->base), "%s", base);
    }
    const char *hint = root ? yyjson_get_str(yyjson_obj_get(root, "hint")) : NULL;
    if (hint) {
        snprintf(probe->hint, sizeof(probe->hint), "%s", hint);
    }
    yyjson_val *changed = root ? yyjson_obj_get(root, "changed_files") : NULL;
    size_t index;
    size_t count;
    yyjson_val *entry;
    yyjson_arr_foreach(changed, index, count, entry) {
        if (yyjson_is_str(entry) && strcmp(yyjson_get_str(entry), "feature.c") == 0) {
            probe->feature_listed = true;
        }
    }
    yyjson_doc_free(doc);
    free(inner);
    free(response);
    if (srv) {
        cbm_mcp_server_free(srv);
    }
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(tmp);
    return ok;
}

TEST(detect_changes_default_base_follows_origin_head_issue1357) {
    detect_default_base_probe_t probe;
    ASSERT_TRUE(detect_default_base_run("trunk", true, NULL, &probe));
    ASSERT_STR_EQ(probe.base, "origin/trunk");
    ASSERT_TRUE(probe.feature_listed);
    PASS();
}

TEST(detect_changes_default_base_falls_back_to_master_issue1357) {
    detect_default_base_probe_t probe;
    ASSERT_TRUE(detect_default_base_run("master", false, NULL, &probe));
    ASSERT_STR_EQ(probe.base, "master");
    ASSERT_TRUE(probe.feature_listed);
    PASS();
}

TEST(detect_changes_explicit_base_is_used_as_given_issue1357) {
    detect_default_base_probe_t probe;
    ASSERT_TRUE(detect_default_base_run("trunk", true, "trunk", &probe));
    ASSERT_STR_EQ(probe.base, "trunk");
    ASSERT_TRUE(probe.feature_listed);
    PASS();
}

TEST(detect_changes_unresolvable_default_names_tried_ref_issue1357) {
    detect_default_base_probe_t probe;
    ASSERT_TRUE(detect_default_base_run("develop", false, NULL, &probe));
    ASSERT_STR_EQ(probe.base, "main");
    ASSERT_NOT_NULL(strstr(probe.hint, "origin/HEAD"));
    ASSERT_NOT_NULL(strstr(probe.hint, "'main'"));
    PASS();
}

/* A git command that does not fit its 2 KiB buffer must never reach the
 * shell: snprintf cut it mid-quote, and the shell ran a cut-off group (a
 * syntax error, or a diff against a shortened ref). detect_changes refuses
 * the request instead; a base_branch of ordinary length still works. */
TEST(detect_changes_refuses_a_truncated_git_command) {
    char *tmp = th_mktempdir("cbm-detect-long");
    ASSERT_NOT_NULL(tmp);
    char repo[CBM_SZ_1K];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    char cache[CBM_SZ_1K];
    snprintf(cache, sizeof(cache), "%s/cache", tmp);
    char file[CBM_SZ_1K];
    snprintf(file, sizeof(file), "%s/a.c", repo);
    bool ok = th_mkdir_p(repo) == 0 && th_mkdir_p(cache) == 0 && dc_git(repo, "init -q") == 0 &&
              dc_git(repo, "symbolic-ref HEAD refs/heads/main") == 0 &&
              th_write_file(file, "int a = 1;\n") == 0 && dc_git(repo, "add a.c") == 0 &&
              dc_git(repo, "commit -q -m base") == 0;
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    ok = ok && cbm_setenv("CBM_CACHE_DIR", cache, 1) == 0;
    cbm_mcp_server_t *srv = ok ? cbm_mcp_server_new(NULL) : NULL;
    cbm_store_t *store = srv ? cbm_mcp_server_store(srv) : NULL;
    const char *project = "detect-long-command-project";
    ok = store && cbm_store_upsert_project(store, project, repo) == CBM_STORE_OK;
    if (ok) {
        cbm_mcp_server_set_project(srv, project);
    }

    enum { LONG_BASE = 2100 };
    static char long_base[LONG_BASE + 1];
    memset(long_base, 'b', LONG_BASE);
    long_base[LONG_BASE] = '\0';
    static char args[LONG_BASE + CBM_SZ_256];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"base_branch\":\"%s\",\"scope\":\"files\"}",
             project, long_base);
    char *refused = ok ? cbm_mcp_handle_tool(srv, "detect_changes", args) : NULL;
    bool refused_ok = refused && strstr(refused, "\"isError\":true") &&
                      strstr(refused, "too long for the git diff command");

    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"base_branch\":\"main\",\"scope\":\"files\"}",
             project);
    char *normal = ok ? cbm_mcp_handle_tool(srv, "detect_changes", args) : NULL;
    bool normal_ok = normal && !strstr(normal, "\"isError\":true") && !strstr(normal, "too long");

    free(refused);
    free(normal);
    if (srv) {
        cbm_mcp_server_free(srv);
    }
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(tmp);
    ASSERT_TRUE(ok);
    ASSERT_TRUE(refused_ok);
    ASSERT_TRUE(normal_ok);
    PASS();
}

static bool uscore_make_db(const char *cache, const char *file, const char *project,
                           const char *fn) {
    char dbpath[CBM_SZ_1K];
    snprintf(dbpath, sizeof(dbpath), "%s/%s", cache, file);
    cbm_store_t *st = cbm_store_open_path(dbpath);
    if (!st) {
        return false;
    }
    bool ok = cbm_store_upsert_project(st, project, "/tmp/x") == CBM_STORE_OK;
    cbm_node_t n = {};
    n.project = project;
    n.label = "Function";
    n.name = fn;
    n.qualified_name = fn;
    n.file_path = "a.py";
    n.start_line = 1;
    n.end_line = 1;
    ok = ok && cbm_store_upsert_node(st, &n) > 0;
    cbm_store_close(st);
    return ok;
}

/* Upstream a8abd976: cache entry classification uses the exact internal
 * names (cbm_is_project_index_db). CI workspace paths produce real project
 * names beginning with one or more underscores; they were hidden from
 * list_projects, lookup and the not-found hint. */
TEST(tool_underscore_projects_visible_in_cache_scans) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-uscore-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    bool seeded =
        uscore_make_db(cache, "__w-org-uscorerepo.db", "__w-org-uscorerepo", "uscore_target_fn") &&
        uscore_make_db(cache, "_config-extra.db", "_config-extra", "uscore_extra_fn") &&
        uscore_make_db(cache, CBM_CROSS_REPO_DB_FILENAME, "hidden-cross", "hidden_fn");
    cbm_mcp_server_t *srv = seeded ? cbm_mcp_server_new(NULL) : NULL;
    bool listed = false;
    bool queried[2] = {false, false};
    bool hidden = false;
    if (srv) {
        char *response = cbm_mcp_handle_tool(srv, "list_projects", "{}");
        listed = response && strstr(response, "__w-org-uscorerepo") &&
                 strstr(response, "_config-extra") && !strstr(response, "hidden-cross");
        free(response);
        const char *args[] = {
            "{\"project\":\"__w-org-uscorerepo\",\"name_pattern\":\"uscore_target_fn\"}",
            "{\"project\":\"_config-extra\",\"name_pattern\":\"uscore_extra_fn\"}"};
        const char *targets[] = {"uscore_target_fn", "uscore_extra_fn"};
        for (size_t i = 0; i < 2; i++) {
            response = cbm_mcp_handle_tool(srv, "search_graph", args[i]);
            queried[i] = response && !strstr(response, "\"isError\":true") &&
                         !strstr(response, "project not found") && strstr(response, targets[i]);
            free(response);
        }
        response = cbm_mcp_handle_tool(
            srv, "search_graph", "{\"project\":\"hidden-cross\",\"name_pattern\":\"hidden_fn\"}");
        hidden = response && strstr(response, "project not found");
        free(response);
        cbm_mcp_server_free(srv);
    }
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(cache);
    ASSERT_TRUE(seeded);
    ASSERT_TRUE(listed);
    ASSERT_TRUE(queried[0]);
    ASSERT_TRUE(queried[1]);
    ASSERT_TRUE(hidden);
    PASS();
}


/* Upstream 7acb5eac (#1300): a worker that exits 0 without writing its
 * response — no file, or an empty one. Reading the empty file as "" made the
 * run a SUCCESS with an empty response. It must be a named failure: no
 * response, the worker log retained, and the last phase the log recorded
 * (incremental.edge_snapshot, not the plain stderr line after it). */
TEST(index_supervisor_clean_exit_without_response_is_named_failure_issue1300) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-index-silent-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *old_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache = old_cache ? strdup(old_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    const char *modes[] = {"silent-exit", "empty-response"};
    const char *phases[] = {"incremental.edge_snapshot", "pass.timing"};
    bool ok[2] = {false, false};
    bool failure_named[2] = {false, false};
    for (int m = 0; m < 2; m++) {
        char args[128];
        snprintf(args, sizeof(args), "{\"__cbm_test_worker\":\"%s\"}", modes[m]);
        cbm_index_worker_result_t r;
        int rc = cbm_index_spawn_worker(args, false, NULL, NULL, 60000, &r);
        bool log_retained = r.worker_log[0] && cbm_file_size(r.worker_log) > 0;
        ok[m] = rc == 0 && r.outcome == CBM_PROC_CLEAN && r.exit_code == 0 && !r.response &&
                r.response_missing && strcmp(r.last_phase, phases[m]) == 0 && log_retained;
        if (!ok[m]) {
            fprintf(stderr, "  #1300 %s: rc=%d outcome=%d response=%p missing=%d phase=%s log=%s\n",
                    modes[m], rc, (int)r.outcome, (void *)r.response, (int)r.response_missing,
                    r.last_phase, r.worker_log);
        }
        char *failure = cbm_mcp_index_worker_no_response_failure(args, &r);
        failure_named[m] = failure && strstr(failure, "no_response") &&
                           strstr(failure, phases[m]) && strstr(failure, "\"isError\":true");
        free(failure);
        if (r.worker_log[0]) {
            (void)cbm_unlink(r.worker_log);
        }
        cbm_index_worker_result_free(&r);
    }
    if (saved_cache) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache, 1);
        free(saved_cache);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(cache);
    ASSERT_TRUE(ok[0]);
    ASSERT_TRUE(ok[1]);
    ASSERT_TRUE(failure_named[0]);
    ASSERT_TRUE(failure_named[1]);
    PASS();
}

TEST(tool_manage_adr_no_project) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":36,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"manage_adr\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "missing required argument: project"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Regression test for use-after-free in handle_manage_adr (get path).
 * MUST FAIL before fix: free(buf) is called before yy_doc_to_str serializes doc,
 * so result field is missing or contains garbage. MUST PASS after fix. */
TEST(tool_manage_adr_get_with_existing_adr) {
    /* Create a temp directory with .code-cortex/adr.md */
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-adr-test-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        PASS(); /* skip if mkdtemp fails */
    }

    char adr_dir[512];
    snprintf(adr_dir, sizeof(adr_dir), "%s/.code-cortex", tmp_dir);
    cbm_mkdir(adr_dir);

    char adr_path[512];
    snprintf(adr_path, sizeof(adr_path), "%s/adr.md", adr_dir);
    FILE *fp = fopen(adr_path, "w");
    ASSERT_NOT_NULL(fp);
    fputs("## PURPOSE\nTest ADR content for regression test.\n\n"
          "## STACK\nC, SQLite.\n\n"
          "## ARCHITECTURE\nMCP server.\n",
          fp);
    fclose(fp);

    /* Create server and register the project */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);
    cbm_store_upsert_project(st, "test-adr-uaf", tmp_dir);
    cbm_mcp_server_set_project(srv, "test-adr-uaf");

    /* Call manage_adr via full JSON-RPC path to exercise cbm_jsonrpc_format_response.
     * The bug: free(buf) before yy_doc_to_str causes garbage JSON; format_response
     * then fails to parse the result and omits the "result" field entirely. */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"manage_adr\","
             "\"arguments\":{\"project\":\"test-adr-uaf\",\"mode\":\"get\"}}}");
    ASSERT_NOT_NULL(resp);
    /* JSON-RPC response must include a "result" field (absent when use-after-free) */
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    /* ADR content must appear in response */
    ASSERT_NOT_NULL(strstr(resp, "PURPOSE"));
    /* Must not be an error */
    ASSERT_NULL(strstr(resp, "\"isError\":true"));
    free(resp);

    /* Clean up */
    cbm_mcp_server_free(srv);
    remove(adr_path);
    rmdir(adr_dir);
    rmdir(tmp_dir);
    PASS();
}

/* issue #256: manage_adr (MCP) and the UI /api/adr endpoints must share ONE
 * backend. A manage_adr(update) write must be readable via cbm_store_adr_get
 * (the exact API the UI's /api/adr GET uses). */
TEST(tool_manage_adr_unified_backend_issue256) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);
    cbm_store_upsert_project(st, "adr-unify", "/tmp/adr-unify");
    cbm_mcp_server_set_project(srv, "adr-unify");

    /* Write via the MCP tool. */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":120,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"manage_adr\",\"arguments\":{\"project\":\"adr-unify\","
             "\"mode\":\"update\",\"content\":\"## PURPOSE\\nUnified ADR backend.\\n\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "updated"));
    free(resp);

    /* Read DIRECTLY via the store API the UI /api/adr uses — must see it. */
    cbm_adr_t adr;
    memset(&adr, 0, sizeof(adr));
    ASSERT_EQ(cbm_store_adr_get(st, "adr-unify", &adr), CBM_STORE_OK);
    ASSERT_NOT_NULL(adr.content);
    ASSERT_NOT_NULL(strstr(adr.content, "Unified ADR backend."));
    cbm_store_adr_free(&adr);

    /* And manage_adr(get) round-trips the same content. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":121,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"manage_adr\",\"arguments\":{\"project\":\"adr-unify\","
             "\"mode\":\"get\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "Unified ADR backend."));
    ASSERT_NULL(strstr(resp, "\"isError\":true"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_ingest_traces_basic) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":37,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"ingest_traces\","
             "\"arguments\":{\"traces\":[{\"caller\":\"a\",\"callee\":\"b\"}]}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "accepted"));
    ASSERT_NOT_NULL(strstr(resp, "traces_received"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_ingest_traces_empty) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":38,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"ingest_traces\","
                                   "\"arguments\":{\"traces\":[]}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "accepted"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  IDLE STORE EVICTION
 * ══════════════════════════════════════════════════════════════════ */

TEST(store_idle_eviction) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_mcp_server_set_project(srv, "test-evict");

    /* Trigger resolve_store via a tool call to set store_last_used */
    char *resp = cbm_mcp_handle_tool(srv, "get_graph_schema", "{\"project\":\"test-evict\"}");
    free(resp);

    ASSERT_TRUE(cbm_mcp_server_has_cached_store(srv));

    /* Evict with 0s timeout → should evict immediately */
    cbm_mcp_server_evict_idle(srv, 0);
    ASSERT_FALSE(cbm_mcp_server_has_cached_store(srv));

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(store_idle_no_eviction_within_timeout) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_mcp_server_set_project(srv, "test-evict");

    char *resp = cbm_mcp_handle_tool(srv, "get_graph_schema", "{\"project\":\"test-evict\"}");
    free(resp);

    ASSERT_TRUE(cbm_mcp_server_has_cached_store(srv));

    /* Evict with large timeout → should NOT evict */
    cbm_mcp_server_evict_idle(srv, 99999);
    ASSERT_TRUE(cbm_mcp_server_has_cached_store(srv));

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(store_idle_evict_protects_initial_store) {
    /* Evicting with NULL server should not crash */
    cbm_mcp_server_evict_idle(NULL, 0);

    /* Evicting server whose store was never accessed via a named project
     * should NOT evict the initial in-memory store (store_last_used == 0). */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_TRUE(cbm_mcp_server_has_cached_store(srv));
    cbm_mcp_server_evict_idle(srv, 0);
    ASSERT_TRUE(cbm_mcp_server_has_cached_store(srv));

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(store_idle_evict_access_resets_timer) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_mcp_server_set_project(srv, "test-evict");

    /* First access */
    char *resp = cbm_mcp_handle_tool(srv, "get_graph_schema", "{\"project\":\"test-evict\"}");
    free(resp);

    /* Second access (resets timer) */
    resp = cbm_mcp_handle_tool(srv, "get_graph_schema", "{\"project\":\"test-evict\"}");
    free(resp);

    ASSERT_TRUE(cbm_mcp_server_has_cached_store(srv));

    /* With large timeout, store should survive */
    cbm_mcp_server_evict_idle(srv, 99999);
    ASSERT_TRUE(cbm_mcp_server_has_cached_store(srv));

    /* With 0 timeout, store should be evicted */
    cbm_mcp_server_evict_idle(srv, 0);
    ASSERT_FALSE(cbm_mcp_server_has_cached_store(srv));

    cbm_mcp_server_free(srv);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  URI HELPERS
 * ══════════════════════════════════════════════════════════════════ */

TEST(parse_file_uri_unix) {
    char path[256];
    ASSERT_TRUE(cbm_parse_file_uri("file:///home/user/project", path, sizeof(path)));
    ASSERT_STR_EQ(path, "/home/user/project");

    ASSERT_TRUE(cbm_parse_file_uri("file:///tmp/test", path, sizeof(path)));
    ASSERT_STR_EQ(path, "/tmp/test");

    ASSERT_TRUE(cbm_parse_file_uri("file:///", path, sizeof(path)));
    ASSERT_STR_EQ(path, "/");
    PASS();
}

TEST(parse_file_uri_windows) {
    char path[256];
    /* Windows drive letter — leading / stripped */
    ASSERT_TRUE(cbm_parse_file_uri("file:///C:/Users/project", path, sizeof(path)));
    ASSERT_STR_EQ(path, "C:/Users/project");

    ASSERT_TRUE(cbm_parse_file_uri("file:///D:/Projects/myapp", path, sizeof(path)));
    ASSERT_STR_EQ(path, "D:/Projects/myapp");
    PASS();
}

TEST(parse_file_uri_invalid) {
    char path[256];
    /* Non-file URI */
    ASSERT_FALSE(cbm_parse_file_uri("https://example.com", path, sizeof(path)));
    ASSERT_STR_EQ(path, "");

    /* Empty string */
    ASSERT_FALSE(cbm_parse_file_uri("", path, sizeof(path)));
    ASSERT_STR_EQ(path, "");

    /* NULL */
    ASSERT_FALSE(cbm_parse_file_uri(NULL, path, sizeof(path)));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SNIPPET TESTS — Port of internal/tools/snippet_test.go
 * ══════════════════════════════════════════════════════════════════ */

#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* Create an MCP server pre-populated with nodes/edges matching Go testSnippetServer.
 * Writes a source file to tmp_dir/project/main.go.
 * Caller must free the server with cbm_mcp_server_free and
 * unlink the source file + rmdir manually. */
static int64_t snippet_mtime_ns(const struct stat *st) {
#ifdef __APPLE__
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    return (int64_t)st->st_mtime * 1000000000LL;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#endif
}

static cbm_mcp_server_t *setup_snippet_server(char *tmp_dir, size_t tmp_sz) {
    /* Create temp dir */
    snprintf(tmp_dir, tmp_sz, "/tmp/cbm_snippet_test_XXXXXX");
    if (!cbm_mkdtemp(tmp_dir))
        return NULL;

    char proj_dir[512];
    snprintf(proj_dir, sizeof(proj_dir), "%s/project", tmp_dir);
    cbm_mkdir(proj_dir);

    /* Write sample source file */
    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/main.go", proj_dir);
    FILE *fp = fopen(src_path, "wb"); /* binary: its hash is stored from sample_source */
    if (!fp)
        return NULL;
    const char *sample_source = "package main\n"
                                "\n"
                                "func HandleRequest() error {\n"
                                "\treturn nil\n"
                                "}\n"
                                "\n"
                                "func ProcessOrder(id int) {\n"
                                "\t// process\n"
                                "}\n"
                                "\n"
                                "func Run() {\n"
                                "\t// server\n"
                                "}\n";
    fputs(sample_source, fp);
    fclose(fp);

    /* Create server with in-memory store */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv)
        return NULL;

    cbm_store_t *st = cbm_mcp_server_store(srv);
    if (!st) {
        cbm_mcp_server_free(srv);
        return NULL;
    }

    const char *proj_name = "test-project";
    cbm_mcp_server_set_project(srv, proj_name);
    cbm_store_upsert_project(st, proj_name, proj_dir);
    struct stat source_stat = {};
    char source_sha[CBM_SHA256_HEX_LEN + 1];
    cbm_sha256_hex(sample_source, strlen(sample_source), source_sha);
    if (stat(src_path, &source_stat) == 0) {
        cbm_store_upsert_file_hash(st, proj_name, "main.go", source_sha,
                                   snippet_mtime_ns(&source_stat), source_stat.st_size);
    }

    /* Create nodes */
    cbm_node_t n_hr = {0};
    n_hr.project = proj_name;
    n_hr.label = "Function";
    n_hr.name = "HandleRequest";
    n_hr.qualified_name = "test-project.cmd.server.main.HandleRequest";
    n_hr.file_path = "main.go";
    n_hr.start_line = 3;
    n_hr.end_line = 5;
    n_hr.properties_json = "{\"signature\":\"func HandleRequest() error\","
                           "\"return_type\":\"error\","
                           "\"is_exported\":true}";
    int64_t id_hr = cbm_store_upsert_node(st, &n_hr);

    cbm_node_t n_po = {0};
    n_po.project = proj_name;
    n_po.label = "Function";
    n_po.name = "ProcessOrder";
    n_po.qualified_name = "test-project.cmd.server.main.ProcessOrder";
    n_po.file_path = "main.go";
    n_po.start_line = 7;
    n_po.end_line = 9;
    n_po.properties_json = "{\"signature\":\"func ProcessOrder(id int)\"}";
    int64_t id_po = cbm_store_upsert_node(st, &n_po);

    cbm_node_t n_run1 = {0};
    n_run1.project = proj_name;
    n_run1.label = "Function";
    n_run1.name = "Run";
    n_run1.qualified_name = "test-project.cmd.server.Run";
    n_run1.file_path = "main.go";
    n_run1.start_line = 11;
    n_run1.end_line = 13;
    int64_t id_run1 = cbm_store_upsert_node(st, &n_run1);

    cbm_node_t n_run2 = {0};
    n_run2.project = proj_name;
    n_run2.label = "Function";
    n_run2.name = "Run";
    n_run2.qualified_name = "test-project.cmd.worker.Run";
    n_run2.file_path = "main.go";
    n_run2.start_line = 11;
    n_run2.end_line = 13;
    cbm_store_upsert_node(st, &n_run2);

    /* Create edges: HandleRequest -> ProcessOrder, HandleRequest -> Run1 */
    cbm_edge_t e1 = {.project = proj_name, .source_id = id_hr, .target_id = id_po, .type = "CALLS"};
    cbm_store_insert_edge(st, &e1);

    cbm_edge_t e2 = {
        .project = proj_name, .source_id = id_hr, .target_id = id_run1, .type = "CALLS"};
    cbm_store_insert_edge(st, &e2);
    (void)id_run1; /* run1 used for edge above */

    return srv;
}

/* SCC condensation (get_architecture aspect "cycles"): a 3-function CALLS
 * cycle A->B->C->A must be reported as one circular dependency of size 3 with
 * all three members; a separate acyclic chain (D->E) must NOT appear. The
 * aspect is opt-in — a default get_architecture call must NOT compute it.
 * (Fork: assertions target the JSON response model — this tree has no TOON /
 * tree-format output.) */
TEST(tool_get_architecture_cycles_detects_scc) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "cycproj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/cyc");

    const char *names[5] = {"A", "B", "C", "D", "E"};
    int64_t id[5];
    for (int i = 0; i < 5; i++) {
        char qn[32];
        snprintf(qn, sizeof(qn), "cycproj.m.%s", names[i]);
        cbm_node_t n = {.project = proj,
                        .label = "Function",
                        .name = names[i],
                        .qualified_name = qn,
                        .file_path = "m.c",
                        .start_line = i + 1,
                        .end_line = i + 2};
        id[i] = cbm_store_upsert_node(st, &n);
        ASSERT_GT(id[i], 0);
    }
    /* cycle A->B->C->A, plus acyclic D->E */
    struct {
        int f;
        int t;
    } e[] = {{0, 1}, {1, 2}, {2, 0}, {3, 4}};
    for (size_t i = 0; i < sizeof(e) / sizeof(e[0]); i++) {
        cbm_edge_t ed = {
            .project = proj, .source_id = id[e[i].f], .target_id = id[e[i].t], .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(st, &ed), 0);
    }

    /* opt-in cycles aspect */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"get_architecture\",\"arguments\":{\"project\":\"cycproj\","
             "\"aspects\":[\"cycles\"]}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"cycles\""));
    ASSERT_NOT_NULL(strstr(inner, "\"size\":3")); /* exactly one SCC, of size 3 */
    ASSERT_NOT_NULL(strstr(inner, "cycproj.m.A"));
    ASSERT_NOT_NULL(strstr(inner, "cycproj.m.B"));
    ASSERT_NOT_NULL(strstr(inner, "cycproj.m.C"));
    ASSERT_NULL(strstr(inner, "cycproj.m.D")); /* acyclic node not in any cycle */
    free(inner);
    free(resp);

    /* default call (no aspects) must NOT run the scan. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":72,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"get_architecture\",\"arguments\":{\"project\":\"cycproj\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "\"cycles\""));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* #2585 fixtures: record main.go's hash row with its real size and either its
 * real or a shifted mtime, and either its real content hash or another
 * file's. This reaches each freshness state without touching file times, which
 * some platforms cannot set precisely. */
static int record_main_go_hash(cbm_store_t *store, const char *tmp, bool real_content,
                               bool real_mtime) {
    char path[512];
    snprintf(path, sizeof(path), "%s/project/main.go", tmp);
    struct stat st = {};
    if (stat(path, &st) != 0) {
        return CBM_STORE_ERR;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return CBM_STORE_ERR;
    }
    char bytes[4096];
    size_t len = fread(bytes, 1, sizeof(bytes), fp);
    fclose(fp);
    char sha[CBM_SHA256_HEX_LEN + 1];
    if (real_content) {
        cbm_sha256_hex(bytes, len, sha);
    } else {
        cbm_sha256_hex("other bytes", strlen("other bytes"), sha);
    }
    int64_t mtime_ns = snippet_mtime_ns(&st);
    if (!real_mtime) {
        mtime_ns -= 1000000000LL;
    }
    return cbm_store_upsert_file_hash(store, "test-project", "main.go", sha, mtime_ns, st.st_size);
}

static char *snippet_process_order(cbm_mcp_server_t *srv, yyjson_doc **doc) {
    char *response =
        cbm_mcp_handle_tool(srv, "get_code_snippet",
                            "{\"project\":\"test-project\","
                            "\"qualified_name\":\"test-project.cmd.server.main.ProcessOrder\"}");
    char *inner = response ? extract_text_content(response) : NULL;
    free(response);
    *doc = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    return inner;
}

/* #2585 (and #1750): the snippet's line range is the indexed range. When the
 * file's bytes are not the indexed bytes, the same range can hold another
 * symbol's code, so the source is withheld rather than misattributed. */
TEST(tool_get_code_snippet_withholds_source_whose_content_drifted_issue2585) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);

    /* Same metadata, different bytes: mtime/size cannot see this, and the
     * indexed range would be sliced from bytes that were never indexed. */
    ASSERT_EQ(record_main_go_hash(store, tmp, false, true), CBM_STORE_OK);
    yyjson_doc *doc = NULL;
    char *inner = snippet_process_order(srv, &doc);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_NULL(strstr(yyjson_get_str(yyjson_obj_get(root, "source")), "func"));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "source_drift")));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "freshness")), "content_changed");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "recommended_action")), "reindex_then_retry");
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "content_verified")));
    yyjson_doc_free(doc);
    free(inner);

    /* The indexed bytes, with current or stale metadata, are served. */
    for (int real_mtime = 1; real_mtime >= 0; real_mtime--) {
        ASSERT_EQ(record_main_go_hash(store, tmp, true, real_mtime == 1), CBM_STORE_OK);
        inner = snippet_process_order(srv, &doc);
        ASSERT_NOT_NULL(doc);
        root = yyjson_doc_get_root(doc);
        ASSERT_NOT_NULL(
            strstr(yyjson_get_str(yyjson_obj_get(root, "source")), "func ProcessOrder"));
        ASSERT_NULL(yyjson_obj_get(root, "source_drift"));
        ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "content_verified")));
        yyjson_doc_free(doc);
        free(inner);
    }

    /* Without a usable hash the previous behavior holds, marked unverified. */
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.go", "", 0, 0), CBM_STORE_OK);
    inner = snippet_process_order(srv, &doc);
    ASSERT_NOT_NULL(doc);
    root = yyjson_doc_get_root(doc);
    ASSERT_NOT_NULL(strstr(yyjson_get_str(yyjson_obj_get(root, "source")), "func ProcessOrder"));
    ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(root, "content_verified")));
    yyjson_doc_free(doc);
    free(inner);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* Fork: inspect_symbol's source excerpt slices the same indexed range through
 * the same reader, so a drifted file withholds it there too. */
TEST(tool_inspect_symbol_withholds_source_whose_content_drifted_issue2585) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    static const char *const args =
        "{\"project\":\"test-project\",\"name\":\"test-project.cmd.server.main.ProcessOrder\"}";

    char *response = cbm_mcp_handle_tool(srv, "inspect_symbol", args);
    char *inner = response ? extract_text_content(response) : NULL;
    free(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "// process")); /* the body, not just the signature */
    ASSERT_NULL(strstr(inner, "source_drift"));
    free(inner);

    ASSERT_EQ(record_main_go_hash(store, tmp, false, true), CBM_STORE_OK);
    response = cbm_mcp_handle_tool(srv, "inspect_symbol", args);
    inner = response ? extract_text_content(response) : NULL;
    free(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "// process"));
    ASSERT_NOT_NULL(strstr(inner, "\"source_drift\":true"));
    ASSERT_NOT_NULL(strstr(inner, "reindex_then_retry"));
    free(inner);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* Context-bomb guard: get_code_snippet on a whole-file node (a Module/File
 * span) used to read the ENTIRE file into one response — a field-eval agent
 * that fell back to a Module snippet pulled ~400KB in a single call. The read
 * must clip at MCP_SNIPPET_MAX_LINES and flag source_clipped, while the exact
 * start/end range stays in the response for a targeted re-read. */
TEST(tool_get_code_snippet_clips_whole_file_node) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_snipcap_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char proj_dir[512];
    snprintf(proj_dir, sizeof(proj_dir), "%s/project", tmp);
    cbm_mkdir(proj_dir);
    char src_path[600];
    snprintf(src_path, sizeof(src_path), "%s/big.py", proj_dir);
    FILE *fp = fopen(src_path, "w");
    ASSERT_NOT_NULL(fp);
    enum { BIG_LINES = 2000 };
    for (int i = 0; i < BIG_LINES; i++) {
        fprintf(fp, "line_%04d = %d  # padding to blow up an unclipped read\n", i, i);
    }
    fclose(fp);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "test-project";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, proj_dir);

    cbm_node_t mod = {0};
    mod.project = proj;
    mod.label = "Module";
    mod.name = "big";
    mod.qualified_name = "test-project.big";
    mod.file_path = "big.py";
    mod.start_line = 1;
    mod.end_line = BIG_LINES;
    ASSERT_GT(cbm_store_upsert_node(st, &mod), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":70,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"get_code_snippet\",\"arguments\":{\"project\":\"test-project\","
             "\"qualified_name\":\"test-project.big\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"source_clipped\":true"));
    /* The whole 2000-line file (~100KB) must NOT be in the response. */
    ASSERT_TRUE(strlen(inner) < 60000);
    /* The last line must be absent (clipped), the first present. */
    ASSERT_NOT_NULL(strstr(inner, "line_0000"));
    ASSERT_NULL(strstr(inner, "line_1999"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    unlink(src_path);
    rmdir(proj_dir);
    rmdir(tmp);
    PASS();
}

/* Cleanup temp files created by setup_snippet_server */
static void cleanup_snippet_dir(const char *tmp_dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/project/main.go", tmp_dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/project", tmp_dir);
    rmdir(path);
    rmdir(tmp_dir);
}

/* Extract the inner "text" value from an MCP tool result JSON.
 * The MCP envelope is: {"content":[{"type":"text","text":"<inner json>"}]}
 * This returns the unescaped inner JSON. Caller must free. */
static char *extract_text_content(const char *mcp_result) {
    if (!mcp_result)
        return NULL;
    yyjson_doc *doc = yyjson_read(mcp_result, strlen(mcp_result), 0);
    if (!doc)
        return strdup(mcp_result); /* fallback */
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *content = yyjson_obj_get(root, "content");
    if (!content) {
        /* Handle JSON-RPC wrapper: {"jsonrpc":...,"result":{"content":[...]}} */
        yyjson_val *rpc_result = yyjson_obj_get(root, "result");
        if (rpc_result) {
            content = yyjson_obj_get(rpc_result, "content");
        }
    }
    if (!content || !yyjson_is_arr(content)) {
        yyjson_doc_free(doc);
        return strdup(mcp_result);
    }
    yyjson_val *item = yyjson_arr_get(content, 0);
    if (!item) {
        yyjson_doc_free(doc);
        return strdup(mcp_result);
    }
    yyjson_val *text = yyjson_obj_get(item, "text");
    const char *str = yyjson_get_str(text);
    char *result = str ? strdup(str) : strdup(mcp_result);
    yyjson_doc_free(doc);
    return result;
}

/* Call get_code_snippet and extract inner text content.
 * Caller must free returned string. */
static char *call_snippet(cbm_mcp_server_t *srv, const char *args_json) {
    char *raw = cbm_mcp_handle_tool(srv, "get_code_snippet", args_json);
    char *text = extract_text_content(raw);
    free(raw);
    return text;
}

/* ── TestSnippet_ExactQN ──────────────────────────────────────── */

TEST(snippet_exact_qn) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"HandleRequest\""));
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    /* Exact match should NOT have match_method */
    ASSERT_NULL(strstr(resp, "\"match_method\""));
    /* Enriched properties */
    ASSERT_NOT_NULL(strstr(resp, "\"signature\":\"func HandleRequest() error\""));
    ASSERT_NOT_NULL(strstr(resp, "\"return_type\":\"error\""));
    /* Caller/callee counts: 0 callers, 2 callees */
    ASSERT_NOT_NULL(strstr(resp, "\"callers\":0"));
    ASSERT_NOT_NULL(strstr(resp, "\"callees\":2"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_QNSuffix ─────────────────────────────────────── */

TEST(snippet_qn_suffix) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = call_snippet(srv, "{\"qualified_name\":\"main.HandleRequest\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"HandleRequest\""));
    ASSERT_NOT_NULL(strstr(resp, "\"match_method\":\"suffix\""));
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_UniqueShortName ──────────────────────────────── */

TEST(snippet_unique_short_name) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "ProcessOrder" is unique — suffix tier matches (QN ends with .ProcessOrder) */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"ProcessOrder\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"ProcessOrder\""));
    ASSERT_NOT_NULL(strstr(resp, "\"match_method\":\"suffix\""));
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_NameTier ─────────────────────────────────────── */

TEST(snippet_name_tier) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "HandleRequest" — suffix tier finds it (QN ends with .HandleRequest) */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"HandleRequest\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"HandleRequest\""));
    ASSERT_NOT_NULL(strstr(resp, "\"match_method\":\"suffix\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_AmbiguousShortName ───────────────────────────── */

TEST(snippet_ambiguous_short_name) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Run" matches 2 nodes — should return suggestions */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Run\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"status\":\"ambiguous\""));
    ASSERT_NOT_NULL(strstr(resp, "\"message\""));
    ASSERT_NOT_NULL(strstr(resp, "\"suggestions\""));
    /* Must NOT have "error" key */
    ASSERT_NULL(strstr(resp, "\"error\""));
    /* Must NOT have "source" */
    ASSERT_NULL(strstr(resp, "\"source\""));
    /* Should have at least 2 suggestions with qualified_name */
    ASSERT_NOT_NULL(strstr(resp, "test-project.cmd.server.Run"));
    ASSERT_NOT_NULL(strstr(resp, "test-project.cmd.worker.Run"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_NotFound ─────────────────────────────────────── */

TEST(snippet_not_found) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = call_snippet(srv, "{\"qualified_name\":\"CompletelyNonexistentFunctionXYZ123\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Should return error or suggestions */
    ASSERT_TRUE(strstr(resp, "not found") || strstr(resp, "suggestions"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_FuzzySuggestions ─────────────────────────────── */

TEST(snippet_fuzzy_suggestions) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Handle" is not an exact QN or suffix — should get not-found guidance */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Handle\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Should guide user to search_graph */
    ASSERT_NOT_NULL(strstr(resp, "search_graph"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_EnrichedProperties ───────────────────────────── */

TEST(snippet_enriched_properties) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"signature\""));
    ASSERT_NOT_NULL(strstr(resp, "\"return_type\""));
    ASSERT_NOT_NULL(strstr(resp, "\"is_exported\":true"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_FuzzyLastSegment ─────────────────────────────── */

TEST(snippet_fuzzy_last_segment) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "auth.handlers.HandleRequest" — suffix match should find HandleRequest */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"auth.handlers.HandleRequest\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Should either find it via suffix or guide to search_graph */
    ASSERT_TRUE(strstr(resp, "HandleRequest") != NULL || strstr(resp, "search_graph") != NULL);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_AutoResolve_Default ──────────────────────────── */

TEST(snippet_auto_resolve_default) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Run" is ambiguous (2 candidates). Without auto_resolve → suggestions */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Run\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"status\":\"ambiguous\""));
    ASSERT_NULL(strstr(resp, "\"source\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_AutoResolve_Enabled ──────────────────────────── */

TEST(snippet_auto_resolve_enabled) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Run" — suffix match should find candidates or guide to search */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Run\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* "Run" matches multiple nodes via suffix → should get suggestions or source */
    ASSERT_TRUE(strstr(resp, "Run") != NULL);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_IncludeNeighbors_Default ─────────────────────── */

TEST(snippet_include_neighbors_default) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Without include_neighbors → NO caller_names/callee_names */
    ASSERT_NULL(strstr(resp, "\"caller_names\""));
    ASSERT_NULL(strstr(resp, "\"callee_names\""));
    /* But should still have counts */
    ASSERT_NOT_NULL(strstr(resp, "\"callers\""));
    ASSERT_NOT_NULL(strstr(resp, "\"callees\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_IncludeNeighbors_Enabled ─────────────────────── */

TEST(snippet_include_neighbors_enabled) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"include_neighbors\":true,\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    /* HandleRequest has 0 callers → no caller_names array */
    ASSERT_NULL(strstr(resp, "\"caller_names\""));
    /* HandleRequest has 2 callees: ProcessOrder and Run */
    ASSERT_NOT_NULL(strstr(resp, "\"callee_names\""));
    ASSERT_NOT_NULL(strstr(resp, "ProcessOrder"));
    ASSERT_NOT_NULL(strstr(resp, "Run"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC PARSING — EDGE CASES
 * ══════════════════════════════════════════════════════════════════ */

TEST(jsonrpc_parse_empty_string) {
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse("", &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_missing_jsonrpc_field) {
    /* jsonrpc field absent — parser defaults to "2.0" if method present */
    const char *line = "{\"id\":1,\"method\":\"initialize\",\"params\":{}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.jsonrpc, "2.0");
    ASSERT_STR_EQ(req.method, "initialize");
    ASSERT_TRUE(req.has_id);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_missing_method) {
    /* method is required — should fail */
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":1,\"params\":{}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_string_id) {
    /* JSON-RPC §4: string and numeric ids are distinct. A string id is
     * preserved verbatim (issue #253), never coerced to a number. */
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":\"99\",\"method\":\"tools/list\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(req.has_id);
    ASSERT_NOT_NULL(req.id_str);
    ASSERT_STR_EQ(req.id_str, "99");
    ASSERT_STR_EQ(req.method, "tools/list");
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_no_params) {
    /* Request with no params field — params_raw should be NULL */
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/list\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_NULL(req.params_raw);
    ASSERT_EQ(req.id, 5);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_extra_whitespace) {
    /* Leading/trailing whitespace and internal spacing in JSON */
    const char *line = "  { \"jsonrpc\" : \"2.0\" , \"id\" : 7 , \"method\" : \"ping\" }  ";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(req.id, 7);
    ASSERT_STR_EQ(req.method, "ping");
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_array_not_object) {
    /* JSON array at root — not a valid JSON-RPC request */
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse("[1,2,3]", &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  ARGUMENT EXTRACTION — EDGE CASES
 * ══════════════════════════════════════════════════════════════════ */

TEST(mcp_get_string_arg_empty_json) {
    /* Empty JSON string — yyjson_read fails → NULL */
    char *val = cbm_mcp_get_string_arg("", "key");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_string_arg_empty_object) {
    /* Valid JSON with no keys → NULL for any key */
    char *val = cbm_mcp_get_string_arg("{}", "key");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_string_arg_nested_value) {
    /* Value is an object, not a string → should return NULL */
    const char *args = "{\"config\":{\"nested\":true},\"name\":\"hello\"}";
    char *val = cbm_mcp_get_string_arg(args, "config");
    ASSERT_NULL(val); /* not a string type */
    val = cbm_mcp_get_string_arg(args, "name");
    ASSERT_NOT_NULL(val);
    ASSERT_STR_EQ(val, "hello");
    free(val);
    PASS();
}

TEST(mcp_get_string_arg_int_value) {
    /* Value is an integer, not a string → NULL */
    char *val = cbm_mcp_get_string_arg("{\"count\":42}", "count");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_int_arg_empty_json) {
    int val = cbm_mcp_get_int_arg("", "key", 99);
    ASSERT_EQ(val, 99);
    PASS();
}

TEST(mcp_get_int_arg_string_value) {
    /* Value is a string, not int → should return default */
    int val = cbm_mcp_get_int_arg("{\"limit\":\"ten\"}", "limit", 5);
    ASSERT_EQ(val, 5);
    PASS();
}

TEST(mcp_get_int_arg_bool_value) {
    /* Value is a bool, not int → default */
    int val = cbm_mcp_get_int_arg("{\"flag\":true}", "flag", -1);
    ASSERT_EQ(val, -1);
    PASS();
}

TEST(mcp_get_bool_arg_empty_json) {
    bool val = cbm_mcp_get_bool_arg("", "key");
    ASSERT_FALSE(val);
    PASS();
}

TEST(mcp_get_bool_arg_int_value) {
    /* Value is int 1, not bool → should return false */
    bool val = cbm_mcp_get_bool_arg("{\"flag\":1}", "flag");
    ASSERT_FALSE(val);
    PASS();
}

TEST(mcp_get_tool_name_empty_json) {
    char *name = cbm_mcp_get_tool_name("");
    ASSERT_NULL(name);
    PASS();
}

TEST(mcp_get_tool_name_missing_name) {
    char *name = cbm_mcp_get_tool_name("{\"arguments\":{}}");
    ASSERT_NULL(name);
    PASS();
}

TEST(mcp_get_arguments_empty_json) {
    char *args = cbm_mcp_get_arguments("");
    ASSERT_NULL(args);
    PASS();
}

TEST(mcp_get_arguments_no_arguments_key) {
    /* No "arguments" key → returns "{}" */
    char *args = cbm_mcp_get_arguments("{\"name\":\"tool\"}");
    ASSERT_NOT_NULL(args);
    ASSERT_STR_EQ(args, "{}");
    free(args);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  FILE URI PARSING — EDGE CASES
 * ══════════════════════════════════════════════════════════════════ */

TEST(parse_file_uri_http_scheme) {
    char path[256];
    ASSERT_FALSE(cbm_parse_file_uri("http://example.com/path", path, sizeof(path)));
    ASSERT_STR_EQ(path, "");
    PASS();
}

TEST(parse_file_uri_ftp_scheme) {
    char path[256];
    ASSERT_FALSE(cbm_parse_file_uri("ftp://server/file.txt", path, sizeof(path)));
    ASSERT_STR_EQ(path, "");
    PASS();
}

TEST(parse_file_uri_buffer_too_small) {
    char path[5]; /* only 5 bytes — path gets truncated */
    ASSERT_TRUE(cbm_parse_file_uri("file:///usr/local/bin", path, sizeof(path)));
    /* snprintf truncates to 4 chars + NUL */
    ASSERT_EQ(strlen(path), 4);
    ASSERT_STR_EQ(path, "/usr");
    PASS();
}

TEST(parse_file_uri_spaces_in_path) {
    char path[256];
    ASSERT_TRUE(cbm_parse_file_uri("file:///home/user/my%20project", path, sizeof(path)));
    /* Raw percent-encoding is preserved (not decoded) */
    ASSERT_STR_EQ(path, "/home/user/my%20project");
    PASS();
}

TEST(parse_file_uri_null_out_path) {
    /* NULL out_path — should not crash */
    ASSERT_FALSE(cbm_parse_file_uri("file:///tmp", NULL, 256));
    PASS();
}

TEST(parse_file_uri_zero_size) {
    char path[256] = "garbage";
    /* out_size=0 → should fail safely */
    ASSERT_FALSE(cbm_parse_file_uri("file:///tmp", path, 0));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SERVER HANDLE — EDGE CASES
 * ══════════════════════════════════════════════════════════════════ */

TEST(server_handle_invalid_json) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp = cbm_mcp_server_handle(srv, "this is not json at all");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"error\""));
    ASSERT_NOT_NULL(strstr(resp, "-32700")); /* Parse error */
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_empty_object) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    /* Valid JSON but no method field → parse error */
    char *resp = cbm_mcp_server_handle(srv, "{}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"error\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_tools_call_missing_name) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    /* tools/call with no tool name in params */
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":50,\"method\":\"tools/call\","
                                   "\"params\":{\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return error about unknown/missing tool */
    ASSERT_NOT_NULL(strstr(resp, "\"id\":50"));
    ASSERT_TRUE(strstr(resp, "error") || strstr(resp, "isError") || strstr(resp, "unknown"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  POLL/GETLINE FILE* BUFFERING FIX
 * ══════════════════════════════════════════════════════════════════ */

#ifndef _WIN32
#include <unistd.h>
#include <signal.h>

/* Signal handler used by alarm() to abort the test if it hangs */
static void alarm_handler(int sig) {
    (void)sig;
    /* Writing to stderr is async-signal-safe */
    const char msg[] = "FAIL: mcp_server_run_rapid_messages timed out (>5s)\n";
    write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(1);
}

TEST(mcp_server_run_rapid_messages) {
    /* Simulate a client sending initialize + notifications/initialized +
     * tools/list all at once (no delays), which exercises the FILE*
     * buffering fix: the first getline() over-reads kernel data into the
     * libc buffer; without the fix, subsequent poll() calls block for 60s.
     *
     * We use alarm(5) to abort the test process if the server hangs. */
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);

    /* Write all 3 messages to the write end in one shot */
    const char *msgs = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                       "\"params\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{}}}\n"
                       "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
                       "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}\n";
    ssize_t written = write(fds[1], msgs, strlen(msgs));
    ASSERT_TRUE(written > 0);
    close(fds[1]); /* EOF signals end of input to the server */

    FILE *in_fp = fdopen(fds[0], "r");
    ASSERT_NOT_NULL(in_fp);

    FILE *out_fp = tmpfile();
    ASSERT_NOT_NULL(out_fp);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* Install alarm to fail the test if cbm_mcp_server_run blocks */
    signal(SIGALRM, alarm_handler);
    alarm(5);

    int rc = cbm_mcp_server_run(srv, in_fp, out_fp);

    alarm(0); /* cancel alarm */
    signal(SIGALRM, SIG_DFL);

    ASSERT_EQ(rc, 0);

    /* Verify both responses are present:
     *   id:1 — initialize response
     *   id:2 — tools/list response (notifications/initialized produces none)
     * and that the tools list payload is included. */
    rewind(out_fp);
    char buf[4096] = {0};
    size_t nread = fread(buf, 1, sizeof(buf) - 1, out_fp);
    ASSERT_TRUE(nread > 0);
    ASSERT_NOT_NULL(strstr(buf, "\"id\":1"));
    ASSERT_NOT_NULL(strstr(buf, "\"id\":2"));
    ASSERT_NOT_NULL(strstr(buf, "tools"));

    cbm_mcp_server_free(srv);
    fclose(out_fp);
    /* in_fp already EOF; fclose cleans up */
    fclose(in_fp);
    PASS();
}
#endif /* !_WIN32 */

/* Issue #235: passing an unrecognised project name to a tool crashed the
 * binary with a buffer overflow while building the "available_projects"
 * error list — collect_db_project_names overflowed projects[CBM_SZ_4K] via
 * an unsigned underflow on (out_sz - offset) once the listed names exceeded
 * the buffer. Fill a temp cache dir with enough long-named .db files to
 * exceed 4 KB, then hit the bad-project path. Under ASan a regression aborts
 * here; the fixed bounds-check keeps it clean and returns a normal error. */
#define ISSUE235_DBNAME(buf, dir, i)                                                         \
    snprintf((buf), sizeof(buf),                                                             \
             "%s/proj_%02d_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" \
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.db",                      \
             (dir), (i))
TEST(tool_bad_project_name_no_overflow_issue235) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-badproj-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        PASS(); /* skip if mkdtemp fails */
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    /* 40 * ~130-char names overflows the 4 KB available-projects buffer. */
    enum { ISSUE235_N = 40 };
    for (int i = 0; i < ISSUE235_N; i++) {
        char name[512];
        ISSUE235_DBNAME(name, cache, i);
        FILE *fp = fopen(name, "w");
        if (fp) {
            fputc('x', fp);
            fclose(fp);
        }
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":"
             "\"search_graph\",\"arguments\":{\"label\":\"Function\","
             "\"project\":\"definitely-not-a-real-project-xyz\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    free(resp);
    cbm_mcp_server_free(srv);

    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    for (int i = 0; i < ISSUE235_N; i++) {
        char name[512];
        ISSUE235_DBNAME(name, cache, i);
        cbm_unlink(name);
    }
    cbm_rmdir(cache);
    PASS();
}
#undef ISSUE235_DBNAME

#ifndef _WIN32
TEST(tool_unknown_project_skips_nonregular_cache_db) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-badproj-fifo-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        PASS();
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char fifo_path[512];
    snprintf(fifo_path, sizeof(fifo_path), "%s/blocked.db", cache);
    ASSERT_EQ(mkfifo(fifo_path, 0600), 0);

    struct timespec start;
    struct timespec finish;
    clock_gettime(CLOCK_MONOTONIC, &start);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_handle_tool(
        srv, "search_graph", "{\"project\":\"definitely-not-indexed\",\"name_pattern\":\"x\"}");
    clock_gettime(CLOCK_MONOTONIC, &finish);

    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    long elapsed_ms =
        (finish.tv_sec - start.tv_sec) * 1000L + (finish.tv_nsec - start.tv_nsec) / 1000000L;
    ASSERT_TRUE(elapsed_ms < 10000);
    free(resp);
    cbm_mcp_server_free(srv);

    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    cbm_unlink(fifo_path);
    cbm_rmdir(cache);
    PASS();
}
#endif

/* A non-string target_projects element used to reach cbm_cross_repo_match as
 * a NULL project name, which it strcmp()s: `target_projects: [1]` crashed the
 * worker (SIGSEGV) instead of failing the call. It is now a tool error, and
 * the mixed-type case is rejected before any element is used. */
TEST(tool_index_repository_cross_repo_rejects_non_string_targets) {
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-xrepo-targets-test-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        PASS();
    }
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    const char *bad_targets[] = {"[1]", "[\"*\",null]", "[{\"p\":\"x\"}]"};
    for (const char *targets : bad_targets) {
        char args[1024];
        snprintf(args, sizeof(args),
                 "{\"repo_path\":\"%s\",\"mode\":\"cross-repo-intelligence\","
                 "\"target_projects\":%s}",
                 tmp_dir, targets);
        char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
        ASSERT_NOT_NULL(resp);
        ASSERT_NOT_NULL(strstr(resp, "must be an array of project-name strings"));
        free(resp);
    }

    cbm_mcp_server_free(srv);
    cbm_rmdir(tmp_dir);
    PASS();
}

/* The cross-repo pass opens other projects' databases only when they exist
 * and under their reader gate: a missing target (moved to trash, never
 * indexed) is skipped, not created empty, and one whose gate is held
 * exclusive (a move in progress) is skipped untouched. */
static std::vector<std::string> g_xr_used;
static void xr_record_used(const char *db_path) {
    g_xr_used.push_back(db_path);
}

TEST(cross_repo_never_creates_missing_target) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s", th_mktempdir("cbm_xrepo_gate"));
    ASSERT_TRUE(cache[0] != '\0');
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char src_db[512];
    char tgt_db[512];
    char missing_db[512];
    snprintf(src_db, sizeof(src_db), "%s/xr-src.db", cache);
    snprintf(tgt_db, sizeof(tgt_db), "%s/xr-tgt.db", cache);
    snprintf(missing_db, sizeof(missing_db), "%s/xr-missing.db", cache);
    const char *dbs[] = {src_db, tgt_db};
    const char *names[] = {"xr-src", "xr-tgt"};
    for (int i = 0; i < 2; i++) {
        cbm_store_t *st = cbm_store_open_path(dbs[i]);
        ASSERT_NOT_NULL(st);
        cbm_store_upsert_project(st, names[i], cache);
        cbm_store_close(st);
    }

    const char *missing[] = {"xr-missing"};
    cbm_cross_repo_result_t r = cbm_cross_repo_match("xr-src", missing, 1);
    bool created = cbm_file_exists(missing_db);
    int scanned_missing = r.projects_scanned;

    const char *present[] = {"xr-tgt"};
    g_xr_used.clear();
    cbm_cross_repo_set_usage_hook(xr_record_used);
    r = cbm_cross_repo_match("xr-src", present, 1);
    cbm_cross_repo_set_usage_hook(NULL);
    int scanned_present = r.projects_scanned;
    /* Both databases the pass opened are reported for usage recording. */
    bool used_src = std::find(g_xr_used.begin(), g_xr_used.end(), src_db) != g_xr_used.end();
    bool used_tgt = std::find(g_xr_used.begin(), g_xr_used.end(), tgt_db) != g_xr_used.end();

    /* The source's reader gate held exclusive (a move in progress): no pass,
     * so nothing is written into a file about to be trashed. */
    cbm_db_lease_t *src_gate = NULL;
    int sgrc = cbm_db_read_gate_acquire(src_db, true, &src_gate);
    r = cbm_cross_repo_match("xr-src", present, 1);
    int scanned_src_moving = r.projects_scanned;
    cbm_db_lease_release(src_gate);

    cbm_db_lease_t *gate = NULL;
    int grc = cbm_db_read_gate_acquire(tgt_db, true, &gate);
    r = cbm_cross_repo_match("xr-src", present, 1);
    int scanned_moving = r.projects_scanned;
    cbm_db_lease_release(gate);

    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(cache);
    ASSERT_FALSE(created);
    ASSERT_EQ(scanned_missing, 0);
    ASSERT_EQ(scanned_present, 1);
    ASSERT_EQ(grc, 0);
    ASSERT_EQ(scanned_moving, 0);
    ASSERT_TRUE(used_src);
    ASSERT_TRUE(used_tgt);
    ASSERT_EQ(sgrc, 0);
    ASSERT_EQ(scanned_src_moving, 0);
    PASS();
}

/* #1211: list_projects only ever advertises the project NAME, never the
 * repo_path, but re-indexing by that same name (the natural next call) used
 * to fall straight to "repo_path is required" because nothing resolved the
 * name back to its stored root_path. Index once by repo_path, then re-index
 * by project name alone and confirm it actually indexes instead of erroring. */
TEST(tool_index_repository_resolves_root_path_from_project_name_issue1211) {
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-index-byname-test-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        PASS();
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-index-byname-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        PASS();
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/main.py", tmp_dir);
    FILE *fp = fopen(src_path, "w");
    ASSERT_NOT_NULL(fp);
    fputs("def main():\n    return 'ok'\n", fp);
    fclose(fp);

    char *project = cbm_project_name_from_path(tmp_dir);
    ASSERT_NOT_NULL(project);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char index_args[1024];
    snprintf(index_args, sizeof(index_args), "{\"repo_path\":\"%s\",\"mode\":\"fast\"}", tmp_dir);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", index_args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\\\"status\\\":\\\"indexed\\\""));
    free(resp);

    char by_name_args[512];
    snprintf(by_name_args, sizeof(by_name_args), "{\"project\":\"%s\",\"mode\":\"fast\"}", project);
    resp = cbm_mcp_handle_tool(srv, "index_repository", by_name_args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "repo_path is required"));
    ASSERT_NOT_NULL(strstr(resp, "\\\"status\\\":\\\"indexed\\\""));
    free(resp);

    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(project);
    remove(src_path);
    th_rmtree(cache);
    cbm_rmdir(tmp_dir);
    PASS();
}

/* Same gap, opposite outcome: a project name that was never indexed has no
 * stored root_path to resolve, so it must still fail with the same clear
 * "repo_path is required" error rather than a resolver crash or silent
 * no-op. Guards the fallback path the fix above added. */
TEST(tool_index_repository_unknown_project_name_still_requires_repo_path) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-index-byname-unknown-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        PASS();
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_handle_tool(srv, "index_repository", "{\"project\":\"never-indexed-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "repo_path is required"));
    free(resp);

    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    cbm_rmdir(cache);
    PASS();
}

/* True when an index response reports a parse-coverage gap of either kind. A
 * one-line fixture whose single range spans the whole file is parse_unusable
 * rather than parse_partial (#963), and both are the same "recorded a miss" fact
 * for these tests. */
static bool mcp_resp_reports_coverage_gap(const char *resp) {
    return resp && (strstr(resp, "\\\"parse_partial_count\\\":0") == NULL ||
                    strstr(resp, "\\\"parse_unusable_count\\\":0") == NULL);
}

/* A partially-parsed file makes indexing write an internal "<name>::missed"
 * miss-graph row into the SAME database as the primary project. Project
 * resolution required exactly ONE row over ALL rows returned by
 * cbm_store_list_projects, which does not filter those — so any project that
 * had ever recorded a parse miss became unresolvable and vanished from
 * list_projects entirely, for a project that plainly was indexed. There is no
 * user-level workaround: a partial parse is not something the operator
 * controls, and re-indexing reproduces the shadow row.
 *
 * The single-primary requirement itself is kept — it is what proves the db
 * belongs to one project rather than being shared or mislabelled — so the
 * control below (a clean project in the same cache) must keep resolving too. */
TEST(tool_list_projects_includes_a_project_with_a_miss_graph) {
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-missgraph-test-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        PASS();
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-missgraph-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        PASS();
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    /* A file the Rust grammar cannot parse — this is what mints the shadow row. */
    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/broken.rs", tmp_dir);
    FILE *fp = fopen(src_path, "w");
    ASSERT_NOT_NULL(fp);
    fputs("fn broken( { let x = ;;; unterminated\n", fp);
    fclose(fp);

    char *project = cbm_project_name_from_path(tmp_dir);
    ASSERT_NOT_NULL(project);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char index_args[1024];
    snprintf(index_args, sizeof(index_args), "{\"repo_path\":\"%s\",\"mode\":\"fast\"}", tmp_dir);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", index_args);
    ASSERT_NOT_NULL(resp);
    /* Precondition: the fixture really did record a parse miss. Without this the
     * test could pass vacuously on a grammar that happens to accept the file.
     * Captured rather than asserted here, for the teardown reason below. */
    bool recorded_a_miss = mcp_resp_reports_coverage_gap(resp);
    free(resp);

    resp = cbm_mcp_handle_tool(srv, "list_projects", "{}");
    bool listed = resp && strstr(resp, project) != NULL;
    free(resp);

    /* Tear down BEFORE asserting. ASSERT returns from the test function, so a
     * failure here would otherwise skip the CBM_CACHE_DIR restore below and
     * leave every later test pointed at this temp cache — turning one honest
     * red into a cascade of unrelated ones and burying the actual cause. */
    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(project);
    remove(src_path);
    th_rmtree(cache);
    cbm_rmdir(tmp_dir);

    ASSERT_TRUE(recorded_a_miss);
    ASSERT_TRUE(listed);
    PASS();
}

/* The test-side caller lives directly under a PROJECT-ROOT tests/ directory
 * with no test_/_test naming (tests/repro/helper.c). is_test_file() in mcp.cpp
 * matched a NESTED ".../tests/..." path but not a project-root-relative one, so
 * this row leaked into results with the default include_tests=false (#1294,
 * secondary bug). The include_tests=true half is the control: it proves the row
 * exists at all, so the default-filtered count cannot pass vacuously. */
TEST(tool_trace_totals_respect_test_filter_tests_root_subtree_issue1294) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "totproj2";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/tot2");

    cbm_node_t tgt = {.project = proj,
                      .label = "Function",
                      .name = "tgt2",
                      .qualified_name = "totproj2.a.tgt2",
                      .file_path = "a.c",
                      .start_line = 1,
                      .end_line = 5};
    int64_t tid = cbm_store_upsert_node(st, &tgt);
    ASSERT_GT(tid, 0);
    cbm_node_t prod = {.project = proj,
                       .label = "Function",
                       .name = "prod_caller2",
                       .qualified_name = "totproj2.a.prod_caller2",
                       .file_path = "a.c",
                       .start_line = 10,
                       .end_line = 15};
    int64_t pid = cbm_store_upsert_node(st, &prod);
    ASSERT_GT(pid, 0);
    cbm_node_t tst = {.project = proj,
                      .label = "Function",
                      .name = "repro_caller",
                      .qualified_name = "totproj2.t.repro_caller",
                      .file_path = "tests/repro/helper.c",
                      .start_line = 1,
                      .end_line = 5};
    int64_t xid = cbm_store_upsert_node(st, &tst);
    ASSERT_GT(xid, 0);
    cbm_edge_t e1 = {.project = proj, .source_id = pid, .target_id = tid, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e1), 0);
    cbm_edge_t e2 = {.project = proj, .source_id = xid, .target_id = tid, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e2), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":92,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"totproj2\","
             "\"function_name\":\"tgt2\",\"direction\":\"inbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    /* Assert on the caller NAMES rather than upstream's callers_total field,
     * which this tree's trace output does not emit. Stronger anyway: it names
     * exactly which row is present and which is filtered. */
    bool default_has_prod = strstr(inner, "prod_caller2") != NULL;
    bool default_has_test = strstr(inner, "repro_caller") != NULL;
    free(inner);
    ASSERT_TRUE(default_has_prod);
    ASSERT_FALSE(default_has_test); /* tests/repro/ row filtered by default */

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":93,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"totproj2\","
             "\"function_name\":\"tgt2\",\"direction\":\"inbound\",\"include_tests\":true}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    bool incl_has_prod = strstr(inner, "prod_caller2") != NULL;
    bool incl_has_test = strstr(inner, "repro_caller") != NULL;
    free(inner);
    ASSERT_TRUE(incl_has_prod);
    ASSERT_TRUE(incl_has_test); /* control: the row exists, so the filter above is real */
    cbm_mcp_server_free(srv);
    PASS();
}

/* search_code full results must preserve valid UTF-8. The old sanitizer replaced
 * every byte > 127 with '?', so any non-English identifier, string or comment
 * came back mangled even though it was perfectly valid UTF-8 — and valid JSON.
 * Measured on a Python fixture before the fix: 39 substituted bytes, zero
 * readable Chinese; after: 0 and 0.
 *
 * Asserts on the BYTES appearing in the response rather than on a fixed JSON
 * column index, so it does not bind to this tree's row layout. */
TEST(search_code_full_preserves_utf8_source) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_srch_utf8_XXXXXX");
    ASSERT_TRUE(cbm_mkdtemp(tmp) != NULL);

    char design_dir[768];
    snprintf(design_dir, sizeof(design_dir), "%s/design", tmp);
    ASSERT_EQ(cbm_mkdir(design_dir), 0);

    char source_path[900];
    snprintf(source_path, sizeof(source_path), "%s/design.md", design_dir);
    FILE *fp = cbm_fopen(source_path, "wb");
    ASSERT_NOT_NULL(fp);
    static const char kCyrillic[] = "Русский текст: бухгалтерский учет.";
    char body[256];
    snprintf(body, sizeof(body), "# accounting-design\n%s\n", kCyrillic);
    ASSERT_EQ(fwrite(body, 1, strlen(body), fp), strlen(body));
    ASSERT_EQ(fclose(fp), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);
    const char *project = "utf8-search";
    cbm_mcp_server_set_project(srv, project);
    cbm_store_upsert_project(st, project, tmp);

    cbm_node_t section = {.project = project,
                          .label = "Section",
                          .name = "accounting-design",
                          .qualified_name = "utf8-search.design.accounting-design",
                          .file_path = "design/design.md",
                          .start_line = 1,
                          .end_line = 2};
    ASSERT_GT(cbm_store_upsert_node(st, &section), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":97,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_code\",\"arguments\":{"
             "\"project\":\"utf8-search\",\"pattern\":\"accounting-design\","
             "\"file_pattern\":\"*.md\",\"mode\":\"full\",\"limit\":5}}}");
    bool kept_utf8 = resp && strstr(resp, "Русский") != NULL;
    /* The control: if the search returned nothing at all, kept_utf8 would be
     * false for the wrong reason. Require the row itself to be present. */
    bool found_row = resp && strstr(resp, "accounting-design") != NULL;
    free(resp);

    cbm_mcp_server_free(srv);
    cbm_unlink(source_path);
    cbm_rmdir(design_dir);
    cbm_rmdir(tmp);

    ASSERT_TRUE(found_row);
    ASSERT_TRUE(kept_utf8);
    PASS();
}

/* POSIX only: Windows always scans with the grep subprocess, which has no cap. */
#if defined(CBM_ENABLE_TEST_SEAMS) && !defined(_WIN32)
/* search_code never reads a file past its size cap: with the cap lowered to
 * 4 KiB, a 300 KiB file is skipped while a small one beside it still matches.
 * (The real cap is 64 MiB; the reader once grew a buffer past it and let a
 * failed allocation throw out of the tool handler.) */
TEST(search_code_skips_files_past_the_scan_cap) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_srch_cap_XXXXXX");
    ASSERT_TRUE(cbm_mkdtemp(tmp) != NULL);
    char small_path[900];
    char big_path[900];
    snprintf(small_path, sizeof(small_path), "%s/small.txt", tmp);
    snprintf(big_path, sizeof(big_path), "%s/big.txt", tmp);
    FILE *fp = cbm_fopen(small_path, "wb");
    ASSERT_NOT_NULL(fp);
    ASSERT_TRUE(fputs("needle_cap_marker small\n", fp) >= 0);
    ASSERT_EQ(fclose(fp), 0);
    fp = cbm_fopen(big_path, "wb");
    ASSERT_NOT_NULL(fp);
    ASSERT_TRUE(fputs("needle_cap_marker big\n", fp) >= 0);
    std::string filler(1023, 'x');
    filler += '\n';
    for (int i = 0; i < 300; i++) {
        ASSERT_TRUE(fputs(filler.c_str(), fp) >= 0);
    }
    ASSERT_EQ(fclose(fp), 0);
    /* Just past the cap, inside the last read's slack: still skipped. */
    char edge_path[900];
    snprintf(edge_path, sizeof(edge_path), "%s/edge.txt", tmp);
    fp = cbm_fopen(edge_path, "wb");
    ASSERT_NOT_NULL(fp);
    ASSERT_TRUE(fputs("needle_cap_marker edge\n", fp) >= 0);
    std::string edge_fill(4200, 'y');
    ASSERT_TRUE(fputs(edge_fill.c_str(), fp) >= 0);
    ASSERT_EQ(fclose(fp), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *project = "scan-cap";
    cbm_mcp_server_set_project(srv, project);
    cbm_store_upsert_project(st, project, tmp);
    cbm_node_t small_file = {.project = project,
                             .label = "File",
                             .name = "small.txt",
                             .qualified_name = "scan-cap.small.txt",
                             .file_path = "small.txt"};
    cbm_node_t big_file = {.project = project,
                           .label = "File",
                           .name = "big.txt",
                           .qualified_name = "scan-cap.big.txt",
                           .file_path = "big.txt"};
    ASSERT_GT(cbm_store_upsert_node(st, &small_file), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &big_file), 0);
    cbm_node_t edge_file = {.project = project,
                            .label = "File",
                            .name = "edge.txt",
                            .qualified_name = "scan-cap.edge.txt",
                            .file_path = "edge.txt"};
    ASSERT_GT(cbm_store_upsert_node(st, &edge_file), 0);

    const char *req = "{\"jsonrpc\":\"2.0\",\"id\":98,\"method\":\"tools/call\","
                      "\"params\":{\"name\":\"search_code\",\"arguments\":{"
                      "\"project\":\"scan-cap\",\"pattern\":\"needle_cap_marker\",\"limit\":5}}}";
    char *uncapped = cbm_mcp_server_handle(srv, req);
    cbm_setenv("CBM_TEST_SEARCH_SCAN_FILE_MAX", "4096", 1);
    char *capped = cbm_mcp_server_handle(srv, req);
    cbm_unsetenv("CBM_TEST_SEARCH_SCAN_FILE_MAX");
    bool uncapped_small = uncapped && strstr(uncapped, "needle_cap_marker small");
    bool uncapped_big = uncapped && strstr(uncapped, "needle_cap_marker big");
    bool capped_small = capped && strstr(capped, "needle_cap_marker small");
    bool capped_big = capped && strstr(capped, "needle_cap_marker big");
    bool uncapped_edge = uncapped && strstr(uncapped, "needle_cap_marker edge");
    bool capped_edge = capped && strstr(capped, "needle_cap_marker edge");
    free(uncapped);
    free(capped);
    cbm_mcp_server_free(srv);
    cbm_unlink(small_path);
    cbm_unlink(big_path);
    cbm_unlink(edge_path);
    cbm_rmdir(tmp);

    ASSERT_TRUE(uncapped_small);
    ASSERT_TRUE(uncapped_big); /* control: the big file matches when uncapped */
    ASSERT_TRUE(capped_small);
    ASSERT_FALSE(capped_big);
    ASSERT_TRUE(uncapped_edge);
    ASSERT_FALSE(capped_edge);
    PASS();
}
#endif

/* A semantic-only search_graph must NOT also return the unfiltered graph. With
 * no structural filter, cbm_store_search matches everything, so appending
 * semantic hits to it produced a response byte-identical to "no filters at all"
 * — measured on a 31-node fixture: 31 of 31 returned for a two-keyword semantic
 * query, the semantic query contributing nothing but noise.
 *
 * The two controls matter as much as the claim: a STRUCTURAL query must be
 * unaffected, and a NO-FILTER query must still return everything. Without them
 * this would pass on a build that had simply broken search_graph. */
TEST(search_graph_semantic_only_skips_structural_scan) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "semonly";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/semonly");

    for (int i = 0; i < 5; i++) {
        char name[32];
        char qn[64];
        snprintf(name, sizeof(name), "fn_%d", i);
        snprintf(qn, sizeof(qn), "semonly.a.fn_%d", i);
        cbm_node_t n = {.project = proj,
                        .label = "Function",
                        .name = name,
                        .qualified_name = qn,
                        .file_path = "a.py",
                        .start_line = 1,
                        .end_line = 2};
        ASSERT_GT(cbm_store_upsert_node(st, &n), 0);
    }

    /* Semantic-only: no structural rows. (Vector search may legitimately return
     * nothing without embeddings; the claim under test is the ABSENCE of the
     * unfiltered structural dump.) */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":80,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_graph\",\"arguments\":{\"project\":\"semonly\","
             "\"semantic_query\":[\"alpha\",\"beta\"]}}}");
    ASSERT_NOT_NULL(resp);
    bool semantic_leaked_structural = strstr(resp, "fn_0") != NULL;
    free(resp);

    /* Control 1: a structural query still returns its rows. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":81,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_graph\",\"arguments\":{\"project\":\"semonly\","
             "\"label\":\"Function\"}}}");
    ASSERT_NOT_NULL(resp);
    bool structural_works = strstr(resp, "fn_0") != NULL;
    free(resp);

    /* Control 2: no filters at all still returns everything. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":82,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_graph\",\"arguments\":{\"project\":\"semonly\"}}}");
    ASSERT_NOT_NULL(resp);
    bool unfiltered_works = strstr(resp, "fn_0") != NULL;
    free(resp);

    cbm_mcp_server_free(srv);
    ASSERT_FALSE(semantic_leaked_structural);
    ASSERT_TRUE(structural_works);
    ASSERT_TRUE(unfiltered_works);
    PASS();
}

/* Coverage gaps must survive an incremental run that does not revisit them.
 * The response used to be built from the PER-RUN parser errors, so re-indexing
 * after touching only a clean neighbour reported parse_partial_count = 0 and
 * the known-broken files appeared to have been fixed. Measured before the fix:
 * 8 -> 0 across two runs of the same tree; after: 8 -> 8.
 *
 * The pipeline persists the complete current coverage set before this response
 * is built, so that set is authoritative and the per-run errors are only the
 * fallback for when it cannot be read. */
TEST(index_response_reports_persisted_coverage_on_reindex) {
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-persistcov-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        PASS();
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-persistcov-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        PASS();
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char broken_path[512];
    char clean_path[512];
    snprintf(broken_path, sizeof(broken_path), "%s/broken.rs", tmp_dir);
    snprintf(clean_path, sizeof(clean_path), "%s/clean.rs", tmp_dir);
    FILE *fp = cbm_fopen(broken_path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs("fn broken( { let x = ;;; unterminated\n", fp);
    ASSERT_EQ(fclose(fp), 0);
    fp = cbm_fopen(clean_path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs("fn clean_one() {}\n", fp);
    ASSERT_EQ(fclose(fp), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", tmp_dir);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(resp);
    bool first_saw_gap = mcp_resp_reports_coverage_gap(resp);
    free(resp);

    /* Re-index after changing ONLY the clean neighbour, so the broken file is
     * not revisited and produces no fresh parser error. */
    fp = cbm_fopen(clean_path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs("fn clean_one() {}\nfn clean_two() {}\n", fp);
    ASSERT_EQ(fclose(fp), 0);

    resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(resp);
    bool reindex_kept_gap = mcp_resp_reports_coverage_gap(resp);
    free(resp);

    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    remove(broken_path);
    remove(clean_path);
    th_rmtree(cache);
    cbm_rmdir(tmp_dir);

    ASSERT_TRUE(first_saw_gap);    /* control: the fixture really is partial */
    ASSERT_TRUE(reindex_kept_gap); /* the claim */
    PASS();
}

/* INV(long-log-override), upstream 71222984: CBM_INDEX_LOG was copied into the
 * 1 KiB logfile path with no length check and opened "wb", so an override
 * longer than that created (or truncated) a file at its cut-off prefix and
 * echoed the cut name as the run's logfile. A path that does not fit is no
 * logfile: the index still completes and reports the skip, nothing is written
 * at the cut name (its directory stays empty), and the response names no
 * logfile. The log root has its links resolved: the kernel bounds the EXPANDED
 * path, and under macOS's /tmp -> /private/tmp link a near-1 KiB path can be
 * neither created nor probed, which would hide the cut-off file. */
TEST(index_long_log_override_writes_no_cut_path) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows: MAX_PATH bounds the fixture's near-1 KiB log path");
#else
    enum { RI_PATH_CAP = 1024, RI_DIR_SEGMENTS = 4, RI_SEGMENT = 200, RI_NAME = 255 };
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-longlog-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp_dir));
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-longlog-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char tmpl[64];
    snprintf(tmpl, sizeof(tmpl), "/tmp/cbm-longlog-root-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpl));
    char logroot[4096];
    ASSERT_NOT_NULL(realpath(tmpl, logroot));

    char good_path[512];
    char big_path[512];
    snprintf(good_path, sizeof(good_path), "%s/good.py", tmp_dir);
    snprintf(big_path, sizeof(big_path), "%s/big.py", tmp_dir);
    FILE *fp = cbm_fopen(good_path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs("def alpha():\n    return 1\n", fp);
    ASSERT_EQ(fclose(fp), 0);
    fp = cbm_fopen(big_path, "wb");
    ASSERT_NOT_NULL(fp);
    for (int i = 0; i < 2 * 1024 * 16; i++) { /* ~2 MiB > the 1 MiB cap below */
        fputs("x = 1  # padding padding padding padding padding padding padd\n", fp);
    }
    ASSERT_EQ(fclose(fp), 0);

    char logdir[RI_PATH_CAP];
    int root_len = snprintf(logdir, sizeof(logdir), "%s", logroot);
    ASSERT_TRUE(root_len > 0 &&
                (size_t)root_len + RI_DIR_SEGMENTS * (RI_SEGMENT + 1) + 2 < sizeof(logdir));
    size_t at = (size_t)root_len;
    for (int seg = 0; seg < RI_DIR_SEGMENTS; seg++) {
        logdir[at++] = '/';
        memset(logdir + at, 'd', RI_SEGMENT);
        at += RI_SEGMENT;
    }
    logdir[at] = '\0';
    char name[RI_NAME + 1];
    memset(name, 'x', RI_NAME);
    memcpy(name, "skip-", 5);
    name[RI_NAME] = '\0';
    char override_path[2 * RI_PATH_CAP];
    snprintf(override_path, sizeof(override_path), "%s/%s", logdir, name);
    char cut[RI_PATH_CAP];
    snprintf(cut, sizeof(cut), "%.*s", RI_PATH_CAP - 1, override_path);
    bool made = cbm_mkdir_p(logdir, 0755) && strlen(override_path) >= RI_PATH_CAP &&
                strlen(cut) > strlen(logdir) + 1;

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    cbm_setenv("CBM_MAX_FILE_BYTES", "1048576", 1);
    cbm_setenv("CBM_INDEX_LOG", override_path, 1);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", tmp_dir);
    char *resp = made ? cbm_mcp_handle_tool(srv, "index_repository", args) : NULL;
    char *inner = resp ? extract_text_content(resp) : NULL;
    free(resp);
    cbm_mcp_server_free(srv);
    cbm_unsetenv("CBM_MAX_FILE_BYTES");
    cbm_unsetenv("CBM_INDEX_LOG");
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }

    bool cut_exists = cbm_file_exists(cut);
    int entries = 0;
    cbm_dir_t *d = cbm_opendir(logdir);
    cbm_dirent_t *entry;
    while (d && (entry = cbm_readdir(d)) != NULL) {
        if (strcmp(entry->name, ".") != 0 && strcmp(entry->name, "..") != 0) {
            entries++;
        }
    }
    if (d) {
        cbm_closedir(d);
    }
    const char *status = NULL;
    long skipped = -1;
    bool has_logfile = true;
    yyjson_doc *doc = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    char status_buf[32] = "";
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        status = yyjson_get_str(yyjson_obj_get(root, "status"));
        snprintf(status_buf, sizeof(status_buf), "%s", status ? status : "");
        skipped = (long)yyjson_get_int(yyjson_obj_get(root, "skipped_count"));
        has_logfile = yyjson_obj_get(root, "logfile") != NULL;
        yyjson_doc_free(doc);
    }
    free(inner);
    th_rmtree(logroot);
    th_rmtree(cache);
    th_rmtree(tmp_dir);

    ASSERT_TRUE(made);
    ASSERT_STR_EQ(status_buf, "indexed");
    ASSERT_GTE(skipped, 1); /* control: the run really had a skip to log */
    ASSERT_FALSE(cut_exists);
    ASSERT_EQ(entries, 0);
    ASSERT_FALSE(has_logfile);
    PASS();
#endif
}

/* #963: a file whose one range covers nearly all of it is reported under its
 * own kind, parse_unusable — indexed, NOT skipped — and each entry names the END
 * of its range as "range_end". The number is not the file length (a grammar can
 * end an error node past the last line) and "lines" already means a definition's
 * span elsewhere in these responses. Checked on both producers: the per-run
 * index response and the persisted index_status report must agree. */
TEST(index_response_reports_parse_unusable_range_end_issue963) {
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-unusable-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        PASS();
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-unusable-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        PASS();
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char bad_path[512];
    char good_path[512];
    snprintf(bad_path, sizeof(bad_path), "%s/unparseable.py", tmp_dir);
    snprintf(good_path, sizeof(good_path), "%s/good.py", tmp_dir);
    FILE *fp = cbm_fopen(bad_path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs(")))\n((( \n]]] [[[\ndef x(:\n", fp);
    ASSERT_EQ(fclose(fp), 0);
    fp = cbm_fopen(good_path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs("def alpha():\n    return 1\n", fp);
    ASSERT_EQ(fclose(fp), 0);

    char *project = cbm_project_name_from_path(tmp_dir);
    ASSERT_NOT_NULL(project);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", tmp_dir);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    char *inner = resp ? extract_text_content(resp) : NULL;
    free(resp);
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", project);
    resp = cbm_mcp_handle_tool(srv, "index_status", args);
    char *status = resp ? extract_text_content(resp) : NULL;
    free(resp);

    /* Parse both before teardown; assert after it (see the neighbours for why). */
    long run_count = -1;
    long run_range_end = -1;
    bool run_has_lines = true;
    bool run_lists_good = true;
    long run_skipped = -1;
    yyjson_doc *d = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    if (d) {
        yyjson_val *root = yyjson_doc_get_root(d);
        run_count = (long)yyjson_get_int(yyjson_obj_get(root, "parse_unusable_count"));
        run_skipped = (long)yyjson_get_int(yyjson_obj_get(root, "skipped_count"));
        yyjson_val *files = yyjson_obj_get(yyjson_obj_get(root, "parse_unusable"), "files");
        run_has_lines = false;
        run_lists_good = false;
        size_t idx = 0;
        size_t fmax = 0;
        yyjson_val *fe = NULL;
        yyjson_arr_foreach(files, idx, fmax, fe) {
            const char *path = yyjson_get_str(yyjson_obj_get(fe, "path"));
            if (path && strstr(path, "good.py")) {
                run_lists_good = true;
            }
            if (path && strstr(path, "unparseable.py")) {
                run_range_end = (long)yyjson_get_int(yyjson_obj_get(fe, "range_end"));
                run_has_lines = yyjson_obj_get(fe, "lines") != NULL;
            }
        }
        yyjson_doc_free(d);
    }
    long status_count = -1;
    long status_range_end = -1;
    d = status ? yyjson_read(status, strlen(status), 0) : NULL;
    if (d) {
        yyjson_val *pu = yyjson_obj_get(yyjson_doc_get_root(d), "parse_unusable");
        status_count = (long)yyjson_get_int(yyjson_obj_get(pu, "count"));
        yyjson_val *files = yyjson_obj_get(pu, "files");
        size_t idx = 0;
        size_t fmax = 0;
        yyjson_val *fe = NULL;
        yyjson_arr_foreach(files, idx, fmax, fe) {
            const char *path = yyjson_get_str(yyjson_obj_get(fe, "path"));
            if (path && strstr(path, "unparseable.py")) {
                status_range_end = (long)yyjson_get_int(yyjson_obj_get(fe, "range_end"));
            }
        }
        yyjson_doc_free(d);
    }
    free(inner);
    free(status);

    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(project);
    remove(bad_path);
    remove(good_path);
    th_rmtree(cache);
    cbm_rmdir(tmp_dir);

    ASSERT_EQ(run_count, 1);
    ASSERT_EQ(run_skipped, 0); /* indexed, so never under skipped[] */
    ASSERT_GT(run_range_end, 0);
    ASSERT_FALSE(run_has_lines); /* the old name is gone, not kept beside */
    ASSERT_FALSE(run_lists_good);
    ASSERT_EQ(status_count, 1);
    ASSERT_EQ(status_range_end, run_range_end);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
/* What one index run reported about a walk-coverage kind: the index_repository
 * count and first detail, and the persisted index_status count. */
typedef struct {
    long run_count;
    long run_skipped;
    long status_count;
    char detail[128];
    char snippet_note[512]; /* get_code_snippet's coverage_note for heavy.py's alpha */
} walk_coverage_seen_t;

/* Index a two-file Python repo with `seam` set to `value`, and read back how the
 * response and index_status report `kind` ("walk_truncated" / "lsp_skipped"). */
static walk_coverage_seen_t index_and_read_walk_coverage(const char *seam, const char *value,
                                                         const char *kind) {
    walk_coverage_seen_t seen = {-1, -1, -1, "", ""};
    char tmp_dir[256];
    char cache[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s", th_mktempdir("cbm-walkcov"));
    snprintf(cache, sizeof(cache), "%s", th_mktempdir("cbm-walkcov-cache"));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    th_write_file(TH_PATH(tmp_dir, "heavy.py"),
                  "import os\n\ndef alpha(x):\n    return os.path.join(x, 'a')\n\n"
                  "def beta():\n    return alpha('b')\n");
    th_write_file(TH_PATH(tmp_dir, "light.py"), "def gamma():\n    return 1\n");
    cbm_setenv(seam, value, 1);

    char *project = cbm_project_name_from_path(tmp_dir);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", tmp_dir);
    char *resp = srv ? cbm_mcp_handle_tool(srv, "index_repository", args) : NULL;
    char *inner = resp ? extract_text_content(resp) : NULL;
    free(resp);
    cbm_unsetenv(seam);
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", project ? project : "");
    resp = srv ? cbm_mcp_handle_tool(srv, "index_status", args) : NULL;
    char *status = resp ? extract_text_content(resp) : NULL;
    free(resp);
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"qualified_name\":\"alpha\"}",
             project ? project : "");
    resp = srv ? cbm_mcp_handle_tool(srv, "get_code_snippet", args) : NULL;
    char *snippet = resp ? extract_text_content(resp) : NULL;
    free(resp);
    yyjson_doc *sd = snippet ? yyjson_read(snippet, strlen(snippet), 0) : NULL;
    if (sd) {
        const char *note = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(sd), "coverage_note"));
        snprintf(seen.snippet_note, sizeof(seen.snippet_note), "%s", note ? note : "");
        yyjson_doc_free(sd);
    }
    free(snippet);

    char count_key[64];
    snprintf(count_key, sizeof(count_key), "%s_count", kind);
    yyjson_doc *d = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    if (d) {
        yyjson_val *root = yyjson_doc_get_root(d);
        seen.run_count = (long)yyjson_get_int(yyjson_obj_get(root, count_key));
        seen.run_skipped = (long)yyjson_get_int(yyjson_obj_get(root, "skipped_count"));
        yyjson_val *files = yyjson_obj_get(yyjson_obj_get(root, kind), "files");
        const char *detail = yyjson_get_str(yyjson_obj_get(yyjson_arr_get(files, 0), "detail"));
        snprintf(seen.detail, sizeof(seen.detail), "%s", detail ? detail : "");
        yyjson_doc_free(d);
    }
    d = status ? yyjson_read(status, strlen(status), 0) : NULL;
    if (d) {
        yyjson_val *section = yyjson_obj_get(yyjson_doc_get_root(d), kind);
        seen.status_count = (long)yyjson_get_int(yyjson_obj_get(section, "count"));
        yyjson_doc_free(d);
    }
    free(inner);
    free(status);
    if (srv) {
        cbm_mcp_server_free(srv);
    }
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(project);
    th_rmtree(cache);
    th_rmtree(tmp_dir);
    return seen;
}

/* Upstream 8c1a9d61: a file whose walk stopped at its budget, or that ran
 * without its LSP walks, was reported as fully indexed — walk_truncated and
 * lsp_skipped were set and nothing read them. Both are now coverage entries,
 * in the index response and in the persisted index_status report, and both
 * stay out of skipped[] because the file WAS indexed. */
TEST(index_response_reports_walk_coverage) {
    walk_coverage_seen_t lsp =
        index_and_read_walk_coverage("CBM_TEST_LSP_SKIP_ON", "heavy.py", "lsp_skipped");
    ASSERT_EQ(lsp.run_count, 1); /* heavy.py only — light.py was not named */
    ASSERT_EQ(lsp.run_skipped, 0);
    ASSERT_EQ(lsp.status_count, 1);
    ASSERT_NOT_NULL(strstr(lsp.detail, "test_seam, "));
    ASSERT_NOT_NULL(strstr(lsp.detail, " nodes"));
    /* get_code_snippet names the skip too: the file's calls are name-only. */
    ASSERT_NOT_NULL(strstr(lsp.snippet_note, "Type-aware call resolution was skipped"));

    /* Every file stops after 8 nodes. */
    walk_coverage_seen_t cut =
        index_and_read_walk_coverage("CBM_TEST_WALK_BUDGET_NODES", "8", "walk_truncated");
    ASSERT_EQ(cut.run_count, 2);
    ASSERT_EQ(cut.run_skipped, 0);
    ASSERT_EQ(cut.status_count, 2);
    ASSERT_EQ(strncmp(cut.detail, "8/", 2), 0);
    ASSERT_NOT_NULL(strstr(cut.detail, " nodes walked"));
    ASSERT_NOT_NULL(strstr(cut.snippet_note, "Extraction stopped partway"));
    PASS();
}
#endif

/* list_projects pages DETERMINISTICALLY. Without the sort, paging over readdir
 * order is meaningless — the order is filesystem-dependent, so page 2 could
 * repeat or skip entries from page 1, and even the unpaginated list differed
 * across platforms.
 *
 * Details are now OPT-IN: opening every project's database to count nodes and
 * edges is what made this slow on a large install, and it now happens for at
 * most `limit` of them. The NAME is always present, because it is the
 * identifier every other tool takes. */
TEST(tool_list_projects_pages_deterministically) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-lp-page-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        PASS();
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* Created in NON-alphabetical order so a passing sort cannot be readdir
     * order by luck. */
    static const char *kNames[] = {"zeta", "alpha", "mike", "bravo"};
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        char dbpath[512];
        snprintf(dbpath, sizeof(dbpath), "%s/%s.db", cache, kNames[i]);
        cbm_store_t *st = cbm_store_open_path(dbpath);
        if (st) {
            cbm_store_upsert_project(st, kNames[i], "/tmp/x");
            cbm_node_t n = {.project = kNames[i],
                            .label = "Function",
                            .name = "f",
                            .qualified_name = "x.f",
                            .file_path = "a.py",
                            .start_line = 1,
                            .end_line = 1};
            cbm_store_upsert_node(st, &n);
            cbm_store_close(st);
        }
    }

    char *resp = cbm_mcp_handle_tool(srv, "list_projects", "{\"offset\":1,\"limit\":2}");
    ASSERT_NOT_NULL(resp);
    const char *bravo = strstr(resp, "bravo");
    const char *mike = strstr(resp, "mike");
    bool sliced = bravo && mike && bravo < mike;      /* the middle two, in order */
    bool excluded_ends = !strstr(resp, "alpha") && !strstr(resp, "zeta");
    bool no_details_by_default = strstr(resp, "size_bytes") == NULL;
    free(resp);

    /* Control: details come back when asked for. */
    resp = cbm_mcp_handle_tool(srv, "list_projects", "{\"include_details\":true}");
    ASSERT_NOT_NULL(resp);
    bool details_on_request = strstr(resp, "size_bytes") != NULL;
    free(resp);

    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(cache);

    ASSERT_TRUE(sliced);
    ASSERT_TRUE(excluded_ends);
    ASSERT_TRUE(no_details_by_default);
    ASSERT_TRUE(details_on_request);
    PASS();
}

/* The prefilter is only safe for plain suffix globs. Moving an arbitrary
 * file_pattern ahead of Select-String is NOT results-preserving: the Windows
 * path applies PowerShell -like to the FULL MatchInfo.Path, while POSIX
 * delegates glob semantics to grep --include. These are the boundary cases that
 * separate "cannot change meaning" from "might".
 *
 * Runs on every platform — the predicate is pure. */
/* Fixture for the oversized-regex tool tests: a project rooted at a temp dir
 * with src/handler.go defining HandleRequest, and a Function node for it. */
static cbm_mcp_server_t *setup_regex_guard_server(char *tmp, size_t tmp_sz, char *src_dir,
                                                  size_t src_sz, char *file, size_t file_sz) {
    snprintf(tmp, tmp_sz, "/tmp/cbm_regex_guard_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        return NULL;
    }
    snprintf(src_dir, src_sz, "%s/src", tmp);
    snprintf(file, file_sz, "%s/handler.go", src_dir);
    if (cbm_mkdir(src_dir) != 0) {
        return NULL;
    }
    FILE *fp = cbm_fopen(file, "wb");
    if (!fp) {
        return NULL;
    }
    (void)fputs("package src\n\nfunc HandleRequest() {}\n", fp);
    (void)fclose(fp);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *project = "regex-guard";
    cbm_mcp_server_set_project(srv, project);
    cbm_store_upsert_project(st, project, tmp);
    cbm_node_t fn = {.project = project,
                     .label = "Function",
                     .name = "HandleRequest",
                     .qualified_name = "regex-guard.src.handler.HandleRequest",
                     .file_path = "src/handler.go",
                     .start_line = 3,
                     .end_line = 3};
    (void)cbm_store_upsert_node(st, &fn);
    return srv;
}

static void cleanup_regex_guard_dir(const char *tmp, const char *src_dir, const char *file) {
    cbm_unlink(file);
    cbm_rmdir(src_dir);
    cbm_rmdir(tmp);
}

/* An over-budget regex is refused by the wrapper before the platform compiler
 * expands it. search_code reports that as a tool error naming the argument and
 * the reason, for path_filter and for a regex=true pattern alike, and keeps
 * answering afterwards. The pattern is 14^4 = 38,416 expanded atoms: over the
 * 32,768-unit budget, and tens of MB to hold even when unguarded. */
TEST(search_code_oversized_path_filter_is_tool_error) {
    char tmp[512], src_dir[768], file[900];
    cbm_mcp_server_t *srv =
        setup_regex_guard_server(tmp, sizeof(tmp), src_dir, sizeof(src_dir), file, sizeof(file));
    ASSERT_NOT_NULL(srv);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":97,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_code\","
             "\"arguments\":{\"pattern\":\"HandleRequest\",\"project\":\"regex-guard\","
             "\"path_filter\":\"((((a){14}){14}){14}){14}\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(resp, "path_filter"));
    ASSERT_NOT_NULL(strstr(resp, "too large to compile"));
    free(resp);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":98,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_code\","
             "\"arguments\":{\"pattern\":\"((((a){14}){14}){14}){14}\",\"regex\":true,"
             "\"project\":\"regex-guard\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(resp, "too large to compile"));
    ASSERT_NOT_NULL(strstr(resp, "regex=true"));
    free(resp);

    /* An uncompilable path_filter is an error too, not a silently dropped filter. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_code\","
             "\"arguments\":{\"pattern\":\"HandleRequest\",\"project\":\"regex-guard\","
             "\"path_filter\":\"src/(\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(resp, "invalid path_filter regex"));
    free(resp);

    /* The server still answers an ordinary filtered call. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":100,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_code\","
             "\"arguments\":{\"pattern\":\"HandleRequest\",\"project\":\"regex-guard\","
             "\"path_filter\":\"^src/\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(strstr(resp, "\"isError\":true") == NULL);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "src/handler.go"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_regex_guard_dir(tmp, src_dir, file);
    PASS();
}

/* search_graph compiles name_pattern inside SQLite's REGEXP function. An
 * over-budget pattern is refused there, the row scan aborts, and the tool
 * reports the reason as a tool error instead of an empty result. The next call
 * answers normally. */
TEST(search_graph_oversized_name_pattern_is_tool_error) {
    char tmp[512], src_dir[768], file[900];
    cbm_mcp_server_t *srv =
        setup_regex_guard_server(tmp, sizeof(tmp), src_dir, sizeof(src_dir), file, sizeof(file));
    ASSERT_NOT_NULL(srv);

    char *resp = cbm_mcp_handle_tool(
        srv, "search_graph",
        "{\"project\":\"regex-guard\",\"name_pattern\":\"((((a){14}){14}){14}){14}\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(resp, "too large to compile"));
    free(resp);

    resp = cbm_mcp_handle_tool(
        srv, "search_graph", "{\"project\":\"regex-guard\",\"name_pattern\":\"^HandleRequest$\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(strstr(resp, "\"isError\":true") == NULL);
    ASSERT_NOT_NULL(strstr(resp, "HandleRequest"));
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_regex_guard_dir(tmp, src_dir, file);
    PASS();
}

TEST(search_code_file_pattern_prefilter_boundaries) {
    ASSERT_TRUE(cbm_search_code_file_pattern_can_prefilter("*.pas"));
    ASSERT_TRUE(cbm_search_code_file_pattern_can_prefilter("*.PAS"));
    ASSERT_TRUE(cbm_search_code_file_pattern_can_prefilter("*.d.ts"));
    ASSERT_TRUE(cbm_search_code_file_pattern_can_prefilter("*.foo-bar_1"));

    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter(NULL));
    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter(""));
    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter(".pas"));
    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter("*.*"));
    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter("src/*.pas"));
    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter("src\\*.pas"));
    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter("*.c++"));
    ASSERT_FALSE(cbm_search_code_file_pattern_can_prefilter("*R&D*.go"));
    PASS();
}

/* The search_code command builder reports a command that did not fit its
 * buffer, so the caller never runs a grep cut mid-quote or without its
 * pattern file. */
TEST(search_code_grep_cmd_reports_truncation) {
    char command[CBM_SZ_4K];
    ASSERT_TRUE(cbm_search_code_build_grep_cmd(command, sizeof(command), false, true, "*.go",
                                               "/tmp/pattern", "/tmp/filelist", "/tmp/root"));
    static char long_pattern[CBM_SZ_4K + 64];
    memset(long_pattern, 'x', sizeof(long_pattern) - 1);
    long_pattern[sizeof(long_pattern) - 1] = '\0';
    ASSERT_FALSE(cbm_search_code_build_grep_cmd(command, sizeof(command), false, true,
                                                long_pattern, "/tmp/pattern", "/tmp/filelist",
                                                "/tmp/root"));
    ASSERT_FALSE(cbm_search_code_build_grep_cmd(command, sizeof(command), true, false,
                                                long_pattern, "/tmp/pattern", "/tmp/filelist",
                                                "/tmp/root"));
    PASS();
}

/* Pins the PowerShell pipeline ORDERING without starting a shell: the cheap
 * path prefilter must run BEFORE the content scan, and the original post-scan
 * filter must survive as a second guard. Windows-only, because the command is
 * only built there. */
TEST(search_code_windows_prefilter_precedes_content_scan) {
#ifdef _WIN32
    char command[CBM_SZ_4K];
    cbm_search_code_build_grep_cmd(command, sizeof(command), false, true, "*.go", "C:/tmp/pattern",
                                   "C:/tmp/filelist", "C:/tmp/root");

    const char *prefilter = strstr(command, "Where-Object { $_ -like '*.go' }");
    const char *content_scan = strstr(command, "ForEach-Object { Select-String");
    const char *postfilter = strstr(command, "Where-Object { $_.Path -like '**.go' }");
    ASSERT_NOT_NULL(prefilter);
    ASSERT_NOT_NULL(content_scan);
    ASSERT_NOT_NULL(postfilter);
    ASSERT_TRUE(prefilter < content_scan);
    ASSERT_TRUE(content_scan < postfilter);

    /* A pattern with an interior wildcard must NOT be prefiltered. */
    cbm_search_code_build_grep_cmd(command, sizeof(command), false, true, "*handler*.go",
                                   "C:/tmp/pattern", "C:/tmp/filelist", "C:/tmp/root");
    ASSERT_NULL(strstr(command, "Where-Object { $_ -like '*handler*.go' }"));
    ASSERT_NOT_NULL(strstr(command, "Where-Object { $_.Path -like '**handler*.go' }"));
    PASS();
#else
    SKIP_PLATFORM("PowerShell prefilter runs on Windows");
#endif
}

/* ══════════════════════════════════════════════════════════════════
 *  SUITE
 * ══════════════════════════════════════════════════════════════════ */

/* ══════════════════════════════════════════════════════════════════
 *  INDEX-FORMAT BOUNDARY  (#769)
 *
 *  File-node QNs keep the file extension, so an index written before that
 *  holds COLLIDED File identities (badge.component.{ts,html,scss} all stripped
 *  to one stem, only one node surviving). Refreshing such an index
 *  incrementally would mint new-format QNs for the changed files only and
 *  leave the old collided node behind — a mixed graph with duplicate nodes
 *  and stale edges.
 *
 *  CBM_INDEX_FORMAT_VERSION is stamped into PRAGMA user_version on every
 *  rebuild. A DB carrying a different value is routed through the full
 *  reindex exactly once (ADR preserved, per #516), and the rebuilt index must
 *  not force a second rebuild on the next unchanged run.
 * ══════════════════════════════════════════════════════════════════ */

enum { IFMT_LOG_BUF = 8192 };
static char g_ifmt_log[IFMT_LOG_BUF];
static size_t g_ifmt_log_len;

static void ifmt_capture_sink(const char *line) {
    size_t n = strlen(line);
    if (g_ifmt_log_len + n + 2 < sizeof(g_ifmt_log)) {
        memcpy(g_ifmt_log + g_ifmt_log_len, line, n);
        g_ifmt_log_len += n;
        g_ifmt_log[g_ifmt_log_len++] = '\n';
        g_ifmt_log[g_ifmt_log_len] = '\0';
    }
}

/* index_repository through the production MCP flow, capturing the routing log
 * (pipeline.route is the only place the decision is visible). */
static char *ifmt_index_capture(cbm_mcp_server_t *srv, const char *repo) {
    char args[512];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", repo);
    g_ifmt_log_len = 0;
    g_ifmt_log[0] = '\0';
    cbm_log_set_sink(ifmt_capture_sink);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    cbm_log_set_sink(NULL);
    return resp;
}

TEST(index_format_stale_db_rebuilds_once_issue769) {
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-index-format-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        FAIL("mkdtemp failed");
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-index-format-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        FAIL("mkdtemp cache failed");
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    /* Component siblings: the exact shape the extension-stripping QN collided. */
    char p_ts[512];
    char p_html[512];
    char p_scss[512];
    snprintf(p_ts, sizeof(p_ts), "%s/badge.component.ts", tmp_dir);
    snprintf(p_html, sizeof(p_html), "%s/badge.component.html", tmp_dir);
    snprintf(p_scss, sizeof(p_scss), "%s/badge.component.scss", tmp_dir);
    th_write_file(p_ts, "export class BadgeComponent {\n  hi() { return 1; }\n}\n");
    th_write_file(p_html, "<div class=\"badge\">hi</div>\n");
    th_write_file(p_scss, ".badge { color: red; }\n");

    char p_header[512];
    char p_source[512];
    snprintf(p_header, sizeof(p_header), "%s/upgrade.h", tmp_dir);
    snprintf(p_source, sizeof(p_source), "%s/upgrade.c", tmp_dir);
    th_write_file(p_header, "int upgrade_target(int value);\n");
    th_write_file(p_source, "int upgrade_target(int value) { return value; }\n");

    char *project = cbm_project_name_from_path(tmp_dir);
    ASSERT_NOT_NULL(project);
    char dbpath[512];
    snprintf(dbpath, sizeof(dbpath), "%s/%s.db", cache, project);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* Run 1: a fresh index stamps the current format. */
    char *resp = ifmt_index_capture(srv, tmp_dir);
    ASSERT_NOT_NULL(resp);
    free(resp);

    cbm_store_t *w = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(w);
    int fmt = -1;
    ASSERT_EQ(cbm_store_get_format_version(w, &fmt), CBM_STORE_OK);
    ASSERT_EQ(fmt, CBM_INDEX_FORMAT_VERSION);

    /* Version 1 had no Declaration nodes. Leave file hashes unchanged so
     * only format invalidation can recover those nodes on the next run. */
    ASSERT_EQ(cbm_store_adr_store(w, project, "index-format-adr"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_delete_nodes_by_label(w, project, "Declaration"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_set_format_version(w, 1), CBM_STORE_OK);
    cbm_store_close(w);

    /* Run 2: stale format forces the full rebuild and surfaces the migration. */
    resp = ifmt_index_capture(srv, tmp_dir);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(g_ifmt_log, "format_change_reindex"));
    ASSERT_NOT_NULL(strstr(resp, "format_migration"));
    free(resp);

    cbm_store_t *r1 = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(r1);
    fmt = -1;
    ASSERT_EQ(cbm_store_get_format_version(r1, &fmt), CBM_STORE_OK);
    ASSERT_EQ(fmt, CBM_INDEX_FORMAT_VERSION);
    cbm_node_t *upgraded = NULL;
    int upgraded_count = 0;
    ASSERT_EQ(
        cbm_store_find_nodes_by_name(r1, project, "upgrade_target", &upgraded, &upgraded_count),
        CBM_STORE_OK);
    int declarations = 0;
    int definitions = 0;
    for (int i = 0; i < upgraded_count; i++) {
        ASSERT_NOT_NULL(upgraded[i].properties_json);
        ASSERT_NOT_NULL(strstr(upgraded[i].properties_json, "declaration_key"));
        if (strcmp(upgraded[i].label, "Declaration") == 0) {
            declarations++;
        }
        if (strcmp(upgraded[i].label, "Function") == 0) {
            definitions++;
        }
    }
    ASSERT_EQ(declarations, 1);
    ASSERT_EQ(definitions, 1);
    cbm_store_free_nodes(upgraded, upgraded_count);
    /* #516: the forced rebuild deletes the DB, so the ADR must be carried. */
    cbm_adr_t adr = {0};
    ASSERT_EQ(cbm_store_adr_get(r1, project, &adr), CBM_STORE_OK);
    ASSERT_NOT_NULL(adr.content);
    ASSERT_NOT_NULL(strstr(adr.content, "index-format-adr"));
    cbm_store_adr_free(&adr);
    cbm_store_close(r1);

    /* Run 3: unchanged and current — no second rebuild, no migration flag. */
    resp = ifmt_index_capture(srv, tmp_dir);
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(g_ifmt_log, "format_change_reindex"));
    ASSERT_NULL(strstr(resp, "format_migration"));
    free(resp);

    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(project);
    remove(p_ts);
    remove(p_html);
    remove(p_scss);
    remove(p_header);
    remove(p_source);
    th_rmtree(cache);
    cbm_rmdir(tmp_dir);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  EXIT_NONZERO QUARANTINE  (upstream #1438)
 *
 *  A worker that exits nonzero (an internal parse-limit abort on a
 *  pathological file) used to abort the WHOLE chunk, discarding every file
 *  indexed for that directory. It is now attributed through the same
 *  marker-journal suspect mechanism as a crash: the offender is quarantined
 *  under phase "error" and the rest of the chunk still indexes.
 *
 *  The two-consecutive-strikes intersection is what keeps this honest — a
 *  SYSTEMIC nonzero exit produces no recurring suspect, so the intersection
 *  is empty and the supervisor gives up instead of quarantining innocents.
 *  Both halves are pinned below.
 * ══════════════════════════════════════════════════════════════════ */

enum {
    IDXPAR_OK = 0,
    IDXPAR_ST_SPAWN = 61,       /* single-threaded recovery spawn happened (RED) */
    IDXPAR_NULL_RESP = 62,      /* supervised entry degraded to NULL */
    IDXPAR_NOT_INDEXED = 63,    /* response lacks status indexed */
    IDXPAR_NO_QUARANTINE = 64,  /* offender missing from skipped[] */
    IDXPAR_INNOCENT_HIT = 65,   /* a good file was quarantined/skipped */
    IDXPAR_GOOD_MISSING = 66,   /* good file's Function absent from the store */
    IDXPAR_NOT_ERROR = 67,      /* systemic failure did not report status error */
    IDXPAR_OUTCOME_WRONG = 68,  /* systemic failure outcome is not exit_nonzero */
};

#ifndef _WIN32
/* The supervised entry point returns the worker's MCP payload, in which the
 * JSON is carried as an ESCAPED string. Accept either form so the assertion
 * does not depend on which layer answered. */
static bool idxpar_response_has(const char *resp, const char *key, const char *value) {
    char plain[128];
    char escaped[256];
    snprintf(plain, sizeof(plain), "\"%s\":\"%s\"", key, value);
    snprintf(escaped, sizeof(escaped), "\\\"%s\\\":\\\"%s\\\"", key, value);
    return strstr(resp, plain) != NULL || strstr(resp, escaped) != NULL;
}

static int idxpar_exit_nonzero_recovery_check(const char *repo_dir) {
    cbm_index_supervisor_mark_host();
    cbm_unsetenv("CBM_INDEX_SUPERVISOR");
    /* Rounds needed: fail+record, fail+quarantine, clean. Generous cap. */
    cbm_setenv("CBM_INDEX_MAX_RESTARTS", "5", 1);
    cbm_setenv("CBM_INDEX_WORKER_TIMEOUT_S", "30", 1);
    cbm_setenv("CBM_TEST_EXIT_ON", "idxpar_exit_nonzero", 1);

    int st_before = cbm_index_supervisor_spawn_st_count();
    char *resp = cbm_mcp_index_run_supervised_path(repo_dir);
    int st_after = cbm_index_supervisor_spawn_st_count();
    cbm_unsetenv("CBM_TEST_EXIT_ON");

    if (st_after != st_before) {
        free(resp);
        return IDXPAR_ST_SPAWN;
    }
    if (!resp) {
        return IDXPAR_NULL_RESP;
    }
    bool indexed = idxpar_response_has(resp, "status", "indexed");
    bool offender_skipped = strstr(resp, "idxpar_exit_nonzero.py") != NULL;
    bool innocent_hit =
        strstr(resp, "idxpar_good_a.py") != NULL || strstr(resp, "idxpar_good_b.py") != NULL;
    bool phase_error =
        idxpar_response_has(resp, "phase", "error") || strstr(resp, "quarantined after error");
    free(resp);
    if (!indexed) {
        return IDXPAR_NOT_INDEXED;
    }
    if (!offender_skipped || !phase_error) {
        return IDXPAR_NO_QUARANTINE;
    }
    if (innocent_hit) {
        return IDXPAR_INNOCENT_HIT;
    }

    /* Store proof: an innocent's Function node exists. */
    char *project = cbm_project_name_from_path(repo_dir);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    int code = IDXPAR_OK;
    if (srv && project) {
        char q[512];
        snprintf(q, sizeof(q),
                 "{\"project\":\"%s\",\"name_pattern\":\"idxpar_good_fn\",\"label\":\"Function\"}",
                 project);
        char *sr = cbm_mcp_handle_tool(srv, "search_graph", q);
        if (!sr || !strstr(sr, "idxpar_good_fn")) {
            code = IDXPAR_GOOD_MISSING;
        }
        free(sr);
    }
    if (srv) {
        cbm_mcp_server_free(srv);
    }
    free(project);
    return code;
}

static int idxpar_systemic_exit_nonzero_give_up_check(const char *repo_dir) {
    cbm_index_supervisor_mark_host();
    cbm_unsetenv("CBM_INDEX_SUPERVISOR");
    cbm_setenv("CBM_INDEX_MAX_RESTARTS", "5", 1);
    cbm_setenv("CBM_INDEX_WORKER_TIMEOUT_S", "30", 1);
    cbm_setenv("CBM_TEST_EXIT_ON", "idxpar_", 1); /* EVERY file exits nonzero */

    char *resp = cbm_mcp_index_run_supervised_path(repo_dir);
    cbm_unsetenv("CBM_TEST_EXIT_ON");

    if (!resp) {
        return IDXPAR_NULL_RESP;
    }
    bool is_error = idxpar_response_has(resp, "status", "error");
    bool is_exit_nonzero = idxpar_response_has(resp, "outcome", "exit_nonzero");
    bool innocent_hit =
        strstr(resp, "idxpar_good_a.py") != NULL || strstr(resp, "idxpar_good_b.py") != NULL;
    free(resp);

    if (!is_error) {
        return IDXPAR_NOT_ERROR;
    }
    if (!is_exit_nonzero) {
        return IDXPAR_OUTCOME_WRONG;
    }
    if (innocent_hit) {
        return IDXPAR_INNOCENT_HIT;
    }
    return IDXPAR_OK;
}

/* Run one check in a forked child: it mutates process-global supervisor state
 * and env, and a fault-injected exit must not take the test runner with it. */
static int idxpar_run_child(int (*check)(const char *), const char *repo_dir, bool *signalled,
                            int *sig) {
    *signalled = false;
    *sig = 0;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(120);
        _exit(check(repo_dir));
    }
    if (pid < 0) {
        return -1;
    }
    int status = 0;
    (void)waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        *signalled = true;
        *sig = WTERMSIG(status);
    }
    return -1;
}
#endif /* !_WIN32 */

TEST(index_recovery_quarantines_exit_nonzero) {
#ifdef _WIN32
    SKIP_PLATFORM("supervised-recovery guard needs fork isolation (POSIX-only)");
#else
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-idxpar-exit-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        FAIL("mkdtemp failed");
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-idxpar-exit-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        FAIL("mkdtemp cache failed");
    }
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char p1[512];
    char p2[512];
    char pc[512];
    snprintf(p1, sizeof(p1), "%s/idxpar_good_a.py", tmp_dir);
    snprintf(p2, sizeof(p2), "%s/idxpar_good_b.py", tmp_dir);
    snprintf(pc, sizeof(pc), "%s/idxpar_exit_nonzero.py", tmp_dir);
    th_write_file(p1, "def idxpar_good_fn():\n    return 'ok'\n");
    th_write_file(p2, "def idxpar_good_fn_b():\n    return 'ok'\n");
    th_write_file(pc, "def idxpar_bad_fn():\n    return 'exit'\n");

    bool signalled = false;
    int sig = 0;
    int code = idxpar_run_child(idxpar_exit_nonzero_recovery_check, tmp_dir, &signalled, &sig);

    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    remove(p1);
    remove(p2);
    remove(pc);
    th_rmtree(cache);
    cbm_rmdir(tmp_dir);

    if (signalled) {
        printf("    child killed by signal %d\n", sig);
    } else if (code != IDXPAR_OK) {
        printf("    child exit code %d\n", code);
    }
    ASSERT_FALSE(signalled);
    ASSERT_EQ(code, IDXPAR_OK);
    PASS();
#endif
}

TEST(index_recovery_systemic_exit_nonzero_gives_up) {
#ifdef _WIN32
    SKIP_PLATFORM("supervised-recovery guard needs fork isolation (POSIX-only)");
#else
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-idxpar-sys-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        FAIL("mkdtemp failed");
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-idxpar-sys-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        FAIL("mkdtemp cache failed");
    }
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char p1[512];
    char p2[512];
    snprintf(p1, sizeof(p1), "%s/idxpar_good_a.py", tmp_dir);
    snprintf(p2, sizeof(p2), "%s/idxpar_good_b.py", tmp_dir);
    th_write_file(p1, "def idxpar_good_fn():\n    return 'ok'\n");
    th_write_file(p2, "def idxpar_good_fn_b():\n    return 'ok'\n");

    bool signalled = false;
    int sig = 0;
    int code =
        idxpar_run_child(idxpar_systemic_exit_nonzero_give_up_check, tmp_dir, &signalled, &sig);

    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    remove(p1);
    remove(p2);
    th_rmtree(cache);
    cbm_rmdir(tmp_dir);

    if (signalled) {
        printf("    child killed by signal %d\n", sig);
    } else if (code != IDXPAR_OK) {
        printf("    child exit code %d\n", code);
    }
    ASSERT_FALSE(signalled);
    ASSERT_EQ(code, IDXPAR_OK);
    PASS();
#endif
}

/* ══════════════════════════════════════════════════════════════════
 *  Agent-helpfulness changes: single-page catalog, evidence-carrying
 *  trace/inspect replies, byte budgets, cwd project resolution, hooks.
 * ══════════════════════════════════════════════════════════════════ */

/* Codex CLI never follows tools/list nextCursor; a page of 8 hid six tools. */
TEST(tools_list_is_one_page) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "nextCursor"));
    ASSERT_NOT_NULL(strstr(resp, "\"list_projects\""));
    ASSERT_NOT_NULL(strstr(resp, "\"detect_changes\""));
    ASSERT_NOT_NULL(strstr(resp, "\"inspect_symbol\""));
    ASSERT_NOT_NULL(strstr(resp, "\"ingest_traces\""));
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Add a caller of ProcessOrder with the properties pass_calls writes. */
static void add_scored_call_edge(cbm_store_t *st, const char *caller_name, const char *caller_file,
                                 int caller_line, const char *props) {
    cbm_node_t *po = NULL;
    int po_n = 0;
    cbm_store_find_nodes_by_name(st, "test-project", "ProcessOrder", &po, &po_n);
    cbm_node_t n = {0};
    n.project = "test-project";
    n.label = "Function";
    n.name = caller_name;
    char qn[256];
    snprintf(qn, sizeof(qn), "test-project.x.%s", caller_name);
    n.qualified_name = qn;
    n.file_path = caller_file;
    n.start_line = caller_line;
    n.end_line = caller_line + 3;
    int64_t caller_id = cbm_store_upsert_node(st, &n);
    if (po_n > 0) {
        cbm_edge_t e = {.project = "test-project",
                        .source_id = caller_id,
                        .target_id = po[0].id,
                        .type = "CALLS",
                        .properties_json = props};
        cbm_store_insert_edge(st, &e);
    }
    cbm_store_free_nodes(po, po_n);
}

TEST(tool_trace_between_preserves_identity_and_filters) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    auto add_node = [&](const char *name, const char *qn, const char *file) {
        cbm_node_t n = {};
        n.project = "test-project";
        n.label = "Function";
        n.name = name;
        n.qualified_name = qn;
        n.file_path = file;
        n.start_line = 3;
        n.end_line = 5;
        return cbm_store_upsert_node(store, &n);
    };
    auto add_edge = [&](int64_t from, int64_t to, const char *props) {
        cbm_edge_t edge = {.project = "test-project", .source_id = from,
                           .target_id = to, .type = "CALLS", .properties_json = props};
        cbm_store_insert_edge(store, &edge);
    };
    int64_t entry = add_node("Entry", "test-project.Entry", "main.go");
    int64_t left = add_node("Bridge", "test-project.left.Bridge", "main.go");
    int64_t right = add_node("Bridge", "test-project.right.Bridge", "main.go");
    int64_t target = add_node("Destination", "test-project.Destination", "main.go");
    int64_t via = add_node("Via", "test-project.Via", "main.go");
    int64_t test = add_node("TestBridge", "test-project.TestBridge", "tests/test_graph.go");
    const char *high = "{\"confidence\":0.95,\"line\":3,\"strategy\":\"test\"}";
    add_edge(entry, left, high);
    add_edge(left, target, "{\"confidence\":0.2,\"line\":3}");
    add_edge(right, target, high);
    add_edge(entry, via, high);
    add_edge(via, test, high);
    add_edge(test, via, high); /* cycle must terminate */
    add_edge(test, target, high);
    auto query = [&](double confidence, bool tests, int depth, int budget) {
        char request[1024];
        snprintf(request, sizeof(request),
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
            "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
            "\"function_name\":\"Destination\",\"from_function\":\"Entry\","
            "\"direction\":\"inbound\",\"depth\":%d,\"min_confidence\":%.2f,"
            "\"include_tests\":%s,\"freshness_mode\":\"index_only\","
            "\"source_context\":1,\"max_bytes\":%d}}}",
            depth, confidence, tests ? "true" : "false", budget);
        char *response = cbm_mcp_server_handle(srv, request);
        char *text = extract_text_content(response);
        free(response);
        return text;
    };
    char *text = query(0, false, 6, 12000);
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"path_found\":true"));
    ASSERT_NOT_NULL(strstr(text, "test-project.left.Bridge"));
    ASSERT_NULL(strstr(text, "test-project.right.Bridge"));
    ASSERT_NULL(strstr(text, "test-project.Via"));
    ASSERT_NOT_NULL(strstr(text, "\"from_step\":0,\"to_step\":1"));
    ASSERT_NOT_NULL(strstr(text, "\"source_start_line\":2"));
    free(text);
    text = query(0.8, false, 6, 12000);
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"path_found\":false"));
    free(text);
    text = query(0.8, true, 6, 12000);
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"path_found\":true"));
    ASSERT_NOT_NULL(strstr(text, "test-project.TestBridge"));
    ASSERT_NULL(strstr(text, "test-project.left.Bridge"));
    ASSERT_NULL(strstr(text, "test-project.right.Bridge"));
    free(text);
    text = query(0.8, true, 2, 12000);
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"path_found\":false"));
    free(text);
    text = query(0, false, 6, 1500);
    ASSERT_NOT_NULL(text);
    ASSERT_TRUE(strlen(text) <= 1500);
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_trace_between_rejects_ambiguous_and_invalid_entries) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    const char *cases[] = {
        "\"from_function\":\"Run\",\"direction\":\"inbound\"",
        "\"from_function\":\"Missing\",\"direction\":\"inbound\"",
        "\"from_function\":\"\",\"direction\":\"inbound\"",
        "\"from_function\":null,\"direction\":\"inbound\"",
        "\"from_function\":\"HandleRequest\\u0000other\",\"direction\":\"inbound\"",
        "\"from_function\":\"HandleRequest\",\"direction\":\"both\"",
        "\"from_function\":\"HandleRequest\",\"direction\":\"inbound\",\"mode\":\"data_flow\"",
        "\"from_function\":\"HandleRequest\",\"direction\":\"inbound\",\"edge_types\":[\"HTTP_CALLS\"]",
        "\"from_function\":\"HandleRequest\",\"direction\":\"inbound\",\"max_work\":0",
        "\"from_function\":\"HandleRequest\",\"direction\":\"inbound\",\"max_work\":100001",
        "\"from_function\":\"HandleRequest\",\"direction\":\"inbound\",\"freshness_mode\":\"loose\"",
        "\"from_function\":\"HandleRequest\",\"direction\":\"inbound\",\"freshness_mode\":7",
        "\"freshness_mode\":\"index_only\"",
        "\"max_work\":100"
    };
    for (const char *args : cases) {
        char request[1024];
        snprintf(request, sizeof(request),
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
            "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
            "\"function_name\":\"ProcessOrder\",%s}}}", args);
        char *response = cbm_mcp_server_handle(srv, request);
        ASSERT_NOT_NULL(response);
        ASSERT_NOT_NULL(strstr(response, "\"isError\":true"));
        free(response);
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

static char *strict_direct_trace(cbm_mcp_server_t *srv, const char *target,
                                 const char *freshness_mode, bool with_source) {
    char request[1024];
    snprintf(request, sizeof(request),
             "{\"jsonrpc\":\"2.0\",\"id\":91,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
             "\"function_name\":\"%s\",\"from_function\":\"HandleRequest\","
             "\"direction\":\"inbound\",\"freshness_mode\":\"%s\"%s}}}",
             target, freshness_mode, with_source ? ",\"source_lines\":2" : "");
    char *response = cbm_mcp_server_handle(srv, request);
    char *inner = extract_text_content(response);
    free(response);
    return inner;
}

TEST(tool_trace_direct_strict_hashes_current_path_and_withholds_source) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    char off_path[512];
    snprintf(off_path, sizeof(off_path), "%s/project/unrelated.go", tmp);
    ASSERT_EQ(th_write_file(off_path, "package main\nfunc NewShortcut() {}\n"), 0);
    char *inner = strict_direct_trace(srv, "ProcessOrder", "strict", true);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"path_found\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"all_path_files_match\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"current_source_relationship_supported\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"current_shortest_path_validated\":false"));
    ASSERT_NOT_NULL(strstr(inner, "\"source_withheld\":true"));
    ASSERT_NULL(strstr(inner, "\"source\":"));
    ASSERT_NULL(strstr(inner, "\"definitions\":"));
    free(inner);
    cbm_unlink(off_path);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_trace_direct_strict_rejects_restored_metadata_content_change) {
#ifdef _WIN32
    SKIP_PLATFORM("exact nanosecond timestamp restoration uses POSIX utimensat");
#else
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    cbm_node_t *handle = NULL;
    int handle_count = 0;
    ASSERT_EQ(cbm_store_find_nodes_by_name(store, "test-project", "HandleRequest", &handle,
                                           &handle_count),
              CBM_STORE_OK);
    cbm_node_t bridge = {.project = "test-project", .label = "Function", .name = "StaleBridge",
                         .qualified_name = "test-project.StaleBridge", .file_path = "main.go",
                         .start_line = 3, .end_line = 5};
    cbm_node_t target = {.project = "test-project", .label = "Function", .name = "StrictTarget",
                         .qualified_name = "test-project.StrictTarget", .file_path = "main.go",
                         .start_line = 7, .end_line = 9};
    int64_t bridge_id = cbm_store_upsert_node(store, &bridge);
    int64_t target_id = cbm_store_upsert_node(store, &target);
    cbm_edge_t first = {.project = "test-project", .source_id = handle[0].id,
                        .target_id = bridge_id, .type = "CALLS"};
    cbm_edge_t second = {.project = "test-project", .source_id = bridge_id,
                         .target_id = target_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &first), 0);
    ASSERT_GT(cbm_store_insert_edge(store, &second), 0);
    cbm_store_free_nodes(handle, handle_count);
    char path[512];
    snprintf(path, sizeof(path), "%s/project/main.go", tmp);
    struct stat before = {};
    ASSERT_EQ(stat(path, &before), 0);
    FILE *fp = fopen(path, "r+");
    ASSERT_NOT_NULL(fp);
    char data[512];
    size_t used = fread(data, 1, sizeof(data) - 1, fp);
    data[used] = '\0';
    char *word = strstr(data, "// process");
    ASSERT_NOT_NULL(word);
    memcpy(word, "// changed", strlen("// changed")); /* same byte count */
    rewind(fp);
    ASSERT_EQ(fwrite(data, 1, used, fp), used);
    ASSERT_EQ(fclose(fp), 0);
    struct timespec times[2] = {};
#ifdef __APPLE__
    times[0] = before.st_atimespec;
    times[1] = before.st_mtimespec;
#else
    times[0] = before.st_atim;
    times[1] = before.st_mtim;
#endif
    ASSERT_EQ(utimensat(AT_FDCWD, path, times, 0), 0);
    struct stat restored = {};
    ASSERT_EQ(stat(path, &restored), 0);
    ASSERT_EQ(restored.st_size, before.st_size);
    ASSERT_EQ(snippet_mtime_ns(&restored), snippet_mtime_ns(&before));

    char *inner = strict_direct_trace(srv, "StrictTarget", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    ASSERT_NOT_NULL(strstr(inner, "content_hash_mismatch"));
    ASSERT_NULL(strstr(inner, "\"path\":"));
    ASSERT_NULL(strstr(inner, "\"caller_edges\":"));
    ASSERT_NULL(strstr(inner, "\"source\":"));
    ASSERT_NULL(strstr(inner, "\"definitions\":"));
    ASSERT_NULL(strstr(inner, "StaleBridge"));
    free(inner);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
#endif
}

TEST(tool_trace_direct_unknown_deleted_outside_and_index_only) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    char path[512];
    snprintf(path, sizeof(path), "%s/project/main.go", tmp);
    struct stat st = {};
    ASSERT_EQ(stat(path, &st), 0);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.go", "",
                                         snippet_mtime_ns(&st), st.st_size),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_delete_file_hash(store, "test-project", "main.go"), CBM_STORE_OK);
    char *inner = strict_direct_trace(srv, "ProcessOrder", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "no_index_metadata"));
    free(inner);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.go", "",
                                         snippet_mtime_ns(&st), st.st_size),
              CBM_STORE_OK);
    inner = strict_direct_trace(srv, "ProcessOrder", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "invalid_index_hash_or_metadata"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    free(inner);

    inner = strict_direct_trace(srv, "ProcessOrder", "index_only", true);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"historical_index_only\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"path_found\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"current_shortest_path_validated\":false"));
    ASSERT_NOT_NULL(strstr(inner, "\"source_range_basis\":\"indexed_range\""));
    ASSERT_NOT_NULL(strstr(inner, "\"current_definition_extent_validated\":false"));
    free(inner);

    const char *valid_sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.go", valid_sha,
                                         snippet_mtime_ns(&st), st.st_size),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_unlink(path), 0);
    inner = strict_direct_trace(srv, "ProcessOrder", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"state\":\"stale\""));
    ASSERT_NOT_NULL(strstr(inner, "\"reason\":\"deleted\""));
    free(inner);

    cbm_node_t outside = {.project = "test-project", .label = "Function", .name = "Outside",
                          .qualified_name = "test-project.Outside", .file_path = "../outside.go",
                          .start_line = 1, .end_line = 2};
    cbm_node_t *handle = NULL;
    int handle_count = 0;
    ASSERT_EQ(cbm_store_find_nodes_by_name(store, "test-project", "HandleRequest", &handle,
                                           &handle_count),
              CBM_STORE_OK);
    int64_t outside_id = cbm_store_upsert_node(store, &outside);
    cbm_edge_t edge = {.project = "test-project", .source_id = handle[0].id,
                       .target_id = outside_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);
    cbm_store_free_nodes(handle, handle_count);
    char *response = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":92,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
             "\"function_name\":\"Outside\",\"from_function\":\"HandleRequest\","
             "\"direction\":\"inbound\"}}}");
    inner = extract_text_content(response);
    free(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "outside_root"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    free(inner);
    ASSERT_EQ(cbm_store_upsert_project(store, "test-project", ""), CBM_STORE_OK);
    inner = strict_direct_trace(srv, "ProcessOrder", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "project_root_unavailable"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    free(inner);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_trace_direct_strict_rejects_metadata_and_file_budget) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    char main_path[512];
    snprintf(main_path, sizeof(main_path), "%s/project/main.go", tmp);
    struct stat main_st = {};
    ASSERT_EQ(stat(main_path, &main_st), 0);
    char main_sha[CBM_SHA256_HEX_LEN + 1];
    int64_t ignored_mtime = 0;
    int64_t ignored_size = 0;
    ASSERT_EQ(cbm_store_get_file_hash(store, "test-project", "main.go", main_sha,
                                      sizeof(main_sha), &ignored_mtime, &ignored_size),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.go", main_sha,
                                         snippet_mtime_ns(&main_st) + 1, main_st.st_size),
              CBM_STORE_OK);
    char *inner = strict_direct_trace(srv, "ProcessOrder", "strict", true);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "metadata_mismatch"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    ASSERT_NULL(strstr(inner, "\"path\":"));
    ASSERT_NULL(strstr(inner, "\"caller_edges\":"));
    ASSERT_NULL(strstr(inner, "\"source\":"));
    ASSERT_NULL(strstr(inner, "\"definitions\":"));
    free(inner);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.go", main_sha,
                                         snippet_mtime_ns(&main_st), main_st.st_size + 1),
              CBM_STORE_OK);
    inner = strict_direct_trace(srv, "ProcessOrder", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "metadata_mismatch"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    free(inner);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.go", main_sha,
                                         snippet_mtime_ns(&main_st), main_st.st_size),
              CBM_STORE_OK);

    const size_t large_size = (size_t)2 * 1024 * 1024 + 1;
    char *large = (char *)malloc(large_size);
    ASSERT_NOT_NULL(large);
    memset(large, 'x', large_size);
    char large_path[512];
    snprintf(large_path, sizeof(large_path), "%s/project/large.go", tmp);
    FILE *fp = fopen(large_path, "wb");
    ASSERT_NOT_NULL(fp);
    ASSERT_EQ(fwrite(large, 1, large_size, fp), large_size);
    ASSERT_EQ(fclose(fp), 0);
    char large_sha[CBM_SHA256_HEX_LEN + 1];
    cbm_sha256_hex(large, large_size, large_sha);
    free(large);
    struct stat large_st = {};
    ASSERT_EQ(stat(large_path, &large_st), 0);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "large.go", large_sha,
                                         snippet_mtime_ns(&large_st), large_st.st_size),
              CBM_STORE_OK);
    cbm_node_t *handle = NULL;
    int handle_count = 0;
    ASSERT_EQ(cbm_store_find_nodes_by_name(store, "test-project", "HandleRequest", &handle,
                                           &handle_count),
              CBM_STORE_OK);
    cbm_node_t large_node = {.project = "test-project",
                             .label = "Function",
                             .name = "LargeTarget",
                             .qualified_name = "test-project.LargeTarget",
                             .file_path = "large.go",
                             .start_line = 1,
                             .end_line = 1};
    int64_t large_id = cbm_store_upsert_node(store, &large_node);
    cbm_edge_t edge = {.project = "test-project", .source_id = handle[0].id,
                       .target_id = large_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);
    cbm_store_free_nodes(handle, handle_count);
    inner = strict_direct_trace(srv, "LargeTarget", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "hash_budget_exhausted"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    ASSERT_NULL(strstr(inner, "\"path\":"));
    ASSERT_NULL(strstr(inner, "\"caller_edges\":"));
    free(inner);
    cbm_unlink(large_path);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
TEST(tool_trace_direct_strict_rejects_aggregate_hash_budget) {
    struct LimitGuard {
        ~LimitGuard() { cbm_mcp_test_set_trace_hash_limits(0, 0); }
    } guard;
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    char second_path[512];
    snprintf(second_path, sizeof(second_path), "%s/project/second.go", tmp);
    const char *second_source = "package main\nfunc AggregateTarget() {}\n";
    ASSERT_EQ(th_write_file(second_path, second_source), 0);
    struct stat first_st = {};
    struct stat second_st = {};
    char first_path[512];
    snprintf(first_path, sizeof(first_path), "%s/project/main.go", tmp);
    ASSERT_EQ(stat(first_path, &first_st), 0);
    ASSERT_EQ(stat(second_path, &second_st), 0);
    char second_sha[CBM_SHA256_HEX_LEN + 1];
    cbm_sha256_hex(second_source, strlen(second_source), second_sha);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "second.go", second_sha,
                                         snippet_mtime_ns(&second_st), second_st.st_size),
              CBM_STORE_OK);
    cbm_node_t *handle = NULL;
    int handle_count = 0;
    ASSERT_EQ(cbm_store_find_nodes_by_name(store, "test-project", "HandleRequest", &handle,
                                           &handle_count),
              CBM_STORE_OK);
    cbm_node_t target = {.project = "test-project",
                         .label = "Function",
                         .name = "AggregateTarget",
                         .qualified_name = "test-project.AggregateTarget",
                         .file_path = "second.go",
                         .start_line = 2,
                         .end_line = 2};
    int64_t target_id = cbm_store_upsert_node(store, &target);
    cbm_edge_t edge = {.project = "test-project", .source_id = handle[0].id,
                       .target_id = target_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);
    cbm_store_free_nodes(handle, handle_count);
    cbm_mcp_test_set_trace_hash_limits((size_t)4 * 1024 * 1024,
                                       (size_t)first_st.st_size + (size_t)second_st.st_size - 1);
    char *inner = strict_direct_trace(srv, "AggregateTarget", "strict", false);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "hash_budget_exhausted"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_path_suppressed\":true"));
    ASSERT_NULL(strstr(inner, "\"path\":"));
    ASSERT_NULL(strstr(inner, "\"caller_edges\":"));
    free(inner);
    cbm_unlink(second_path);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}
#endif

TEST(tool_trace_path_current_source_and_budget) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    const char *request =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
        "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
        "\"function_name\":\"HandleRequest\",\"direction\":\"outbound\","
        "\"source_lines\":2,\"max_bytes\":12000}}}";
    char *response = cbm_mcp_server_handle(srv, request);
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "source_note"));
    ASSERT_NOT_NULL(strstr(response, "source_clipped"));
    ASSERT_NOT_NULL(strstr(response, "func ProcessOrder"));
    free(response);

    /* A stale graph must not serve cached source bytes. */
    char path[512];
    snprintf(path, sizeof(path), "%s/project/main.go", tmp);
    FILE *fp = fopen(path, "w");
    ASSERT_NOT_NULL(fp);
    /* Physical line numbers must survive lines longer than an I/O buffer. */
    for (int i = 0; i < 6000; i++) {
        fputc(' ', fp);
    }
    fputs("package main\n\nfunc HandleRequest() error {\nreturn nil\n}\n\n"
          "func Replacement() {\n// changed on disk\n}\n", fp);
    fclose(fp);
    response = cbm_mcp_server_handle(srv, request);
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "func Replacement"));
    ASSERT_NULL(strstr(response, "func ProcessOrder"));
    free(response);

    add_scored_call_edge(cbm_mcp_server_store(srv), "ContextCaller", "main.go", 3,
                        "{\"callee\":\"ProcessOrder\",\"confidence\":1,\"line\":7}");
    response = cbm_mcp_server_handle(srv,
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{"
        "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
        "\"function_name\":\"ProcessOrder\",\"direction\":\"inbound\",\"source_context\":1}}}");
    ASSERT_NOT_NULL(response);
    char *context_text = extract_text_content(response);
    ASSERT_NOT_NULL(context_text);
    ASSERT_NOT_NULL(strstr(context_text, "\"source_start_line\":6"));
    ASSERT_NOT_NULL(strstr(context_text, "func Replacement"));
    ASSERT_NOT_NULL(strstr(context_text, "changed on disk"));
    free(context_text);
    free(response);

    response = cbm_mcp_server_handle(srv,
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{"
        "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
        "\"function_name\":\"HandleRequest\",\"source_lines\":500,\"max_bytes\":1500}}}");
    ASSERT_NOT_NULL(response);
    yyjson_doc *doc = yyjson_read(response, strlen(response), 0);
    yyjson_val *result = yyjson_obj_get(yyjson_doc_get_root(doc), "result");
    const char *payload = yyjson_get_str(yyjson_obj_get(
        yyjson_arr_get(yyjson_obj_get(result, "content"), 0), "text"));
    ASSERT_NOT_NULL(payload);
    ASSERT(strlen(payload) <= 1500);
    yyjson_doc_free(doc);
    free(response);
    remove(path);
    response = cbm_mcp_server_handle(srv, request);
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "source_unavailable"));
    ASSERT_NULL(strstr(response, "func Replacement"));
    free(response);
    for (int i = 0; i < 20; i++) {
        char name[64];
        snprintf(name, sizeof(name), "TraceBudgetCaller%d", i);
        add_scored_call_edge(cbm_mcp_server_store(srv), name, "main.go", 3,
                            "{\"callee\":\"ProcessOrder\",\"confidence\":1}");
    }
    response = cbm_mcp_server_handle(srv,
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{"
        "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
        "\"function_name\":\"ProcessOrder\",\"direction\":\"inbound\",\"max_bytes\":1500}}}");
    ASSERT_NOT_NULL(response);
    char *bounded = extract_text_content(response);
    ASSERT_NOT_NULL(bounded);
    ASSERT(strlen(bounded) <= 1500);
    ASSERT_NOT_NULL(strstr(bounded, "trace exceeds max_bytes"));
    ASSERT_NOT_NULL(strstr(response, "\"isError\":true"));
    free(bounded);
    free(response);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_trace_path_carries_location_and_call_site) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    add_scored_call_edge(cbm_mcp_server_store(srv), "Dispatch", "svc/dispatch.go", 40,
                         "{\"callee\":\"ProcessOrder\",\"confidence\":0.42,"
                         "\"strategy\":\"unique_name\",\"line\":42}");

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
             "\"function_name\":\"ProcessOrder\",\"direction\":\"inbound\",\"depth\":1}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    /* Caller nodes carry their definition location... */
    ASSERT_NOT_NULL(strstr(inner, "\"file\":\"svc/dispatch.go\""));
    ASSERT_NOT_NULL(strstr(inner, "\"start_line\":40"));
    /* ...and edges carry the call site plus the resolver's real confidence
     * (the store used to hardcode 1.0). */
    ASSERT_NOT_NULL(strstr(inner, "\"from_file\":\"svc/dispatch.go\""));
    ASSERT_NOT_NULL(strstr(inner, "\"line\":42"));
    ASSERT_NOT_NULL(strstr(inner, "\"strategy\":\"unique_name\""));
    ASSERT_NOT_NULL(strstr(inner, "\"confidence\":0.42"));
    free(inner);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_trace_test_nodes_do_not_spend_result_budget) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    auto add = [&](const char *name, const char *file) {
        char qn[256];
        snprintf(qn, sizeof(qn), "test-project.budget.%s", name);
        cbm_node_t node = {.project = "test-project", .label = "Function", .name = name,
                          .qualified_name = qn, .file_path = file, .start_line = 1, .end_line = 3};
        return cbm_store_upsert_node(store, &node);
    };
    auto edge = [&](int64_t from, int64_t to) {
        cbm_edge_t e = {.project = "test-project", .source_id = from, .target_id = to,
                        .type = "CALLS", .properties_json = "{\"confidence\":0.38,\"line\":2}"};
        cbm_store_insert_edge(store, &e);
    };
    int64_t target = add("BudgetTarget", "src/target.c");
    for (int i = 0; i < 101; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "BudgetTest%d", i);
        edge(add(name, "Tests/callers.c"), target);
    }
    int64_t near_node = add("BudgetNear", "src/chain.c");
    int64_t middle = add("BudgetMiddle", "src/chain.c");
    int64_t start = add("BudgetStart", "src/chain.c");
    edge(near_node, target);
    edge(middle, near_node);
    edge(start, middle);
    for (bool include_tests : {false, true}) {
        char request[1024];
        snprintf(request, sizeof(request),
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
            "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
            "\"function_name\":\"BudgetTarget\",\"from_function\":\"BudgetStart\","
            "\"direction\":\"inbound\",\"depth\":3,\"include_tests\":%s,"
            "\"freshness_mode\":\"index_only\"}}}",
            include_tests ? "true" : "false");
        char *response = cbm_mcp_server_handle(srv, request);
        ASSERT_NOT_NULL(response);
        char *text = extract_text_content(response);
        ASSERT_NOT_NULL(text);
        ASSERT_NOT_NULL(strstr(text, "\"traversal_strategy\":\"targeted_forward_bfs\""));
        ASSERT_NOT_NULL(strstr(text, "\"path_found\":true"));
        ASSERT_NOT_NULL(strstr(text, "\"traversal_examined_edges\":3"));
        ASSERT_NOT_NULL(strstr(text, "\"traversal_visited_nodes\":4"));
        ASSERT_NOT_NULL(strstr(text, "\"traversal_truncated\":false"));
        free(text);
        free(response);
    }
    for (int max_work : {2, 3}) {
        char request[1024];
        snprintf(request, sizeof(request),
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
            "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
            "\"function_name\":\"BudgetTarget\",\"from_function\":\"BudgetStart\","
            "\"direction\":\"inbound\",\"depth\":3,\"max_work\":%d,"
            "\"freshness_mode\":\"index_only\"}}}", max_work);
        char *response = cbm_mcp_server_handle(srv, request);
        ASSERT_NOT_NULL(response);
        char *text = extract_text_content(response);
        ASSERT_NOT_NULL(text);
        ASSERT_NOT_NULL(strstr(text, max_work == 2 ? "\"path_found\":false"
                                                   : "\"path_found\":true"));
        ASSERT_NOT_NULL(strstr(text, max_work == 2 ? "\"traversal_truncated\":true"
                                                   : "\"traversal_truncated\":false"));
        char examined[64];
        snprintf(examined, sizeof(examined), "\"traversal_examined_edges\":%d", max_work);
        ASSERT_NOT_NULL(strstr(text, examined));
        free(text);
        free(response);
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(store_bfs_result_and_examined_caps_are_truthful) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    cbm_node_t node = {.project = "test-project", .label = "Function", .name = "CapTarget",
                      .qualified_name = "test-project.CapTarget", .file_path = "src/target.c",
                      .start_line = 1, .end_line = 3};
    int64_t target = cbm_store_upsert_node(store, &node);
    for (int i = 0; i < 101; ++i) {
        char name[64], qn[128];
        snprintf(name, sizeof(name), "CapCaller%d", i);
        snprintf(qn, sizeof(qn), "test-project.%s", name);
        node.name = name;
        node.qualified_name = qn;
        node.file_path = i < 100 ? "tests/callers.c" : "src/caller.c";
        cbm_edge_t edge = {.project = "test-project", .source_id = cbm_store_upsert_node(store, &node),
                           .target_id = target, .type = "CALLS", .properties_json = "{}"};
        cbm_store_insert_edge(store, &edge);
    }
    const char *types[] = {"CALLS"};
    auto accept = [](const char *path, void *) { return strncmp(path, "tests/", 6) != 0; };
    cbm_traverse_result_t tr = {};
    ASSERT_EQ(cbm_store_bfs_filtered(store, target, "inbound", types, 1, 1, 100, 100,
                                     accept, nullptr, &tr), CBM_STORE_OK);
    ASSERT_EQ(tr.visited_count, 0);
    ASSERT_TRUE(tr.truncated); // scan budget exhausted by excluded nodes
    cbm_store_traverse_free(&tr);
    ASSERT_EQ(cbm_store_bfs_filtered(store, target, "inbound", types, 1, 1, 100, 101,
                                     accept, nullptr, &tr), CBM_STORE_OK);
    ASSERT_EQ(tr.visited_count, 1);
    ASSERT_EQ(tr.edge_count, 1);
    ASSERT_FALSE(tr.truncated); // exactly the examined budget, no extra row
    cbm_store_traverse_free(&tr);
    for (int cap : {100, 101}) {
        ASSERT_EQ(cbm_store_bfs(store, target, "inbound", types, 1, 1, cap, &tr), CBM_STORE_OK);
        ASSERT_EQ(tr.visited_count, cap);
        ASSERT_EQ(tr.edge_count, cap);
        ASSERT_EQ(tr.truncated, cap == 100);
        cbm_store_traverse_free(&tr);
        ASSERT_EQ(cbm_store_bfs_trail(store, target, "inbound", types, 1, 1, 1, cap, &tr), CBM_STORE_OK);
        ASSERT_EQ(tr.visited_count, cap);
        ASSERT_EQ(tr.truncated, cap == 100);
        cbm_store_traverse_free(&tr);
    }
    ASSERT_EQ(cbm_store_bfs(store, target, "inbound", types, 1, 1, 0, &tr), CBM_STORE_OK);
    ASSERT_EQ(tr.visited_count, 0);
    ASSERT_TRUE(tr.truncated);
    cbm_store_traverse_free(&tr);
    ASSERT_EQ(cbm_store_bfs_filtered(store, target, "inbound", types, 1, 1, 100, 0,
                                     accept, nullptr, &tr), CBM_STORE_ERR);
    cbm_store_traverse_free(&tr);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(store_bfs_null_filter_still_enforces_examined_cap) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    cbm_node_t node = {.project = "test-project", .label = "Function", .name = "NullFilterTarget",
                      .qualified_name = "test-project.NullFilterTarget", .file_path = "src/target.c",
                      .start_line = 1, .end_line = 3};
    int64_t target = cbm_store_upsert_node(store, &node);
    int64_t first_caller = 0;
    const char *types[] = {"CALLS"};
    for (int i = 0; i < 3; ++i) {
        char name[64], qn[128];
        snprintf(name, sizeof(name), "NullFilterCaller%d", i);
        snprintf(qn, sizeof(qn), "test-project.%s", name);
        node.name = name;
        node.qualified_name = qn;
        int64_t caller = cbm_store_upsert_node(store, &node);
        if (i == 0) {
            first_caller = caller;
        }
        cbm_edge_t edge = {.project = "test-project", .source_id = caller, .target_id = target,
                           .type = "CALLS", .properties_json = "{}"};
        cbm_store_insert_edge(store, &edge);
        if (i == 0 || i == 2) {
            cbm_traverse_result_t tr = {};
            ASSERT_EQ(cbm_store_bfs_filtered(store, target, "inbound", types, 1, 1, 3, 1,
                                             nullptr, nullptr, &tr), CBM_STORE_OK);
            ASSERT_EQ(tr.visited_count, 1);
            ASSERT_EQ(tr.edge_count, 1);
            ASSERT_EQ(tr.visited[0].node.id, first_caller);
            ASSERT_EQ(tr.edges[0].source_id, first_caller);
            ASSERT_EQ(tr.truncated, i == 2);
            cbm_store_traverse_free(&tr);
        }
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_trace_path_test_filter_is_case_insensitive) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    /* "Tests/" (capital T, as in PcapPlusPlus) must count as a test path. */
    add_scored_call_edge(cbm_mcp_server_store(srv), "SuiteCaller", "Tests/Orders/Suite.go", 10,
                         "{\"confidence\":0.9,\"strategy\":\"lsp_direct\",\"line\":11}");

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
             "\"function_name\":\"ProcessOrder\",\"direction\":\"inbound\",\"depth\":1}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "SuiteCaller")); /* filtered from callers AND caller_edges */
    free(resp);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
             "\"function_name\":\"ProcessOrder\",\"direction\":\"inbound\",\"depth\":1,"
             "\"include_tests\":true}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "SuiteCaller"));
    ASSERT_NOT_NULL(strstr(resp, "\"is_test\":true"));
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

static int64_t inspect_test_node(cbm_store_t *store, const char *label, const char *name,
                                 const char *qn, const char *file, int line, const char *props) {
    cbm_node_t node = {};
    node.project = "test-project";
    node.label = label;
    node.name = name;
    node.qualified_name = qn;
    node.file_path = file;
    node.start_line = line;
    node.end_line = line;
    node.properties_json = props;
    return cbm_store_upsert_node(store, &node);
}

static char *inspect_test_call(cbm_mcp_server_t *srv, const char *args) {
    char request[16384];
    snprintf(request, sizeof(request),
             "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"inspect_symbol\",\"arguments\":%s}}",
             args);
    char *response = cbm_mcp_server_handle(srv, request);
    char *text = response ? extract_text_content(response) : nullptr;
    free(response);
    return text;
}

TEST(tool_inspect_symbol_uses_graph_declarations) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *key = "{\"declaration_key\":\"scope-int\"}";
    inspect_test_node(store, "Function", "target", "test-project.engine.target", "engine.c", 20,
                      key);
    // None of these files exist: locations must come from graph data alone.
    inspect_test_node(store, "Declaration", "target", "test-project.api.__decl_1.target",
                      "api/Public.h", 3, key);
    inspect_test_node(store, "Declaration", "target", "test-project.api.__decl_2.target",
                      "api/Public.h", 3, key);
    inspect_test_node(store, "Declaration", "target", "test-project.api.__decl_3.target",
                      "api/Wrong.h", 8, "{\"declaration_key\":\"other-scope-int\"}");
    inspect_test_node(store, "Declaration", "target", "test-project.api.__decl_4.target",
                      "api/Overload.h", 9, "{\"declaration_key\":\"scope-double\"}");
    char *text = inspect_test_call(
        srv, "{\"project\":\"test-project\",\"symbol\":\"target\",\"source_lines\":0}");
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"label\":\"Function\""));
    ASSERT_NOT_NULL(strstr(text, "\"declared_in_total\":1"));
    ASSERT_NOT_NULL(strstr(text, "\"file\":\"api/Public.h\",\"line\":3"));
    ASSERT_NULL(strstr(text, "api/Wrong.h"));
    ASSERT_NULL(strstr(text, "api/Overload.h"));
    ASSERT_NULL(strstr(text, "also_defined_as"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_overload_family_labels_scope_and_declarations) {
    char tmp[256];
    auto *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    auto *store = cbm_mcp_server_store(srv);
    auto family = inspect_test_node(store, "OverloadSet", "target", "test-project.api.target", "api.cpp", 0, "{}");
    auto caller = inspect_test_node(store, "Function", "caller", "test-project.use.caller", "use.cpp", 1, "{}");
    cbm_edge_t edge = {.project = "test-project", .source_id = caller, .target_id = family, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);
    inspect_test_node(store, "Function", "target", "test-project.api.target@overload_10",
                      "api.cpp", 3, "{\"declaration_key\":\"int\",\"signature\":\"(int x)\"}");
    inspect_test_node(store, "Function", "target", "test-project.api.target@overload_50",
                      "api.cpp", 4, "{\"declaration_key\":\"double\",\"signature\":\"(double x)\"}");
    inspect_test_node(store, "Declaration", "target", "test-project.header.__decl_1.target",
                      "api.h", 1, "{\"declaration_key\":\"int\"}");
    inspect_test_node(store, "Declaration", "target", "test-project.header.__decl_2.target",
                      "api.h", 2, "{\"declaration_key\":\"double\"}");
    char *text = inspect_test_call(srv,
        "{\"project\":\"test-project\",\"symbol\":\"target\",\"source_lines\":0,\"max_bytes\":2000}");
    ASSERT_NOT_NULL(text);
    ASSERT(strlen(text) <= 2000);
    ASSERT_NOT_NULL(strstr(text, "\"relationship_scope\":\"overload_family\""));
    ASSERT_NOT_NULL(strstr(text, "\"declared_in_total\":2"));
    ASSERT_NOT_NULL(strstr(text, "also_defined_as"));
    ASSERT_NOT_NULL(strstr(text, "use.cpp"));
    free(text);
    text = inspect_test_call(srv,
        "{\"project\":\"test-project\",\"symbol\":\"test-project.api.target\",\"source_lines\":0}");
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"relationship_scope\":\"overload_family\""));
    ASSERT_NOT_NULL(strstr(text, "\"declared_in_total\":2"));
    free(text);
    text = inspect_test_call(srv,
        "{\"project\":\"test-project\",\"symbol\":\"test-project.api.target@overload_10\",\"source_lines\":0}");
    ASSERT_NOT_NULL(text);
    ASSERT_NULL(strstr(text, "relationship_scope"));
    ASSERT_NOT_NULL(strstr(text, "\"declared_in_total\":1"));
    free(text);
    inspect_test_node(store, "Function", "target", "test-project.other.target@overload_1",
                      "other.cpp", 1, "{}");
    text = inspect_test_call(srv, "{\"project\":\"test-project\",\"symbol\":\"target\"}");
    ASSERT_NOT_NULL(text);
    ASSERT_NULL(strstr(text, "relationship_scope"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_declarations_page_with_budget) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *key = "{\"declaration_key\":\"repeated-int\"}";
    inspect_test_node(store, "Function", "repeated", "test-project.engine.repeated", "engine.c", 1,
                      key);
    for (int i = 23; i >= 0; i--) {
        char qn[128], file[128];
        snprintf(qn, sizeof(qn), "test-project.api.__decl_%02d.repeated", i);
        snprintf(file, sizeof(file), "api/copy%02d.h", i);
        inspect_test_node(store, "Declaration", "repeated", qn, file, 1, key);
    }
    int offset = 0;
    while (offset < 24) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"test-project\",\"symbol\":\"repeated\","
                 "\"source_lines\":0,\"max_bytes\":1500,\"declarations_offset\":%d}",
                 offset);
        char *text = inspect_test_call(srv, args);
        ASSERT_NOT_NULL(text);
        ASSERT(strlen(text) <= 1500);
        yyjson_doc *doc = yyjson_read(text, strlen(text), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "declared_in_total")), 24);
        int shown = (int)yyjson_get_int(yyjson_obj_get(root, "declared_in_shown"));
        ASSERT(shown > 0);
        yyjson_val *decls = yyjson_obj_get(root, "declared_in");
        ASSERT_EQ(yyjson_arr_size(decls), shown);
        for (int i = 0; i < shown; i++) {
            char expected[128];
            snprintf(expected, sizeof(expected), "api/copy%02d.h", offset + i);
            ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(decls, (size_t)i), "file")),
                          expected);
        }
        offset += shown;
        ASSERT_EQ(yyjson_get_bool(yyjson_obj_get(root, "declared_in_has_more")), offset < 24);
        yyjson_doc_free(doc);
        free(text);
    }
    ASSERT_EQ(offset, 24);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_header_only_equivalent_declarations) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *key = "{\"declaration_key\":\"scope-int\"}";
    inspect_test_node(store, "Declaration", "api_only", "test-project.a.__decl_1.ns.api_only",
                      "a.h", 1, key);
    inspect_test_node(store, "Declaration", "api_only", "test-project.b.__decl_1.ns.api_only",
                      "b.h", 1, key);
    for (const char *symbol : {"api_only", "ns::api_only", "test-project.a.__decl_1.ns.api_only"}) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"test-project\",\"symbol\":\"%s\",\"source_lines\":0}", symbol);
        char *text = inspect_test_call(srv, args);
        ASSERT_NOT_NULL(text);
        ASSERT_NULL(strstr(text, "\"error\""));
        ASSERT_NOT_NULL(strstr(text, "\"label\":\"Declaration\""));
        ASSERT_NOT_NULL(strstr(text, "\"declared_in_total\":2"));
        free(text);
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_scoped_declaration_finds_callers) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *key = "{\"declaration_key\":\"ns-target-int\"}";
    inspect_test_node(store, "Declaration", "target", "test-project.api.__decl_1.ns.target",
                      "api.h", 1, key);
    int64_t target = inspect_test_node(store, "Function", "target", "test-project.engine.target",
                                       "engine.c", 5, key);
    int64_t caller = inspect_test_node(store, "Function", "caller", "test-project.user.caller",
                                       "user.c", 9, "{}");
    cbm_edge_t edge = {.project = "test-project",
                       .source_id = caller,
                       .target_id = target,
                       .type = "CALLS",
                       .properties_json = "{\"line\":10,\"confidence\":1}"};
    cbm_store_insert_edge(store, &edge);
    // A different lexical scope must never enter this join.
    inspect_test_node(store, "Function", "target", "test-project.other.target", "other.c", 5,
                      "{\"declaration_key\":\"other-target-int\"}");
    for (const char *symbol : {"ns::target", "test-project.api.__decl_1.ns.target"}) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"test-project\",\"symbol\":\"%s\",\"source_lines\":0}", symbol);
        char *text = inspect_test_call(srv, args);
        ASSERT_NOT_NULL(text);
        ASSERT_NULL(strstr(text, "\"error\""));
        ASSERT_NOT_NULL(strstr(text, "\"label\":\"Function\""));
        ASSERT_NOT_NULL(strstr(text, "\"file\":\"engine.c\""));
        ASSERT_NOT_NULL(strstr(text, "\"callers_total\":1"));
        ASSERT_NOT_NULL(strstr(text, "\"file\":\"user.c\""));
        ASSERT_NULL(strstr(text, "other.c"));
        free(text);
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_unions_calls_to_declaration_and_definition) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *key = "{\"declaration_key\":\"ns-target-int\"}";
    int64_t declaration = inspect_test_node(store, "Declaration", "target",
        "test-project.api.__decl_1.ns.target", "api.h", 1, key);
    int64_t definition = inspect_test_node(store, "Function", "target",
        "test-project.engine.target", "engine.c", 5, key);
    int64_t caller = inspect_test_node(store, "Function", "caller", "test-project.user.caller",
                                       "user.c", 9, "{}");
    cbm_edge_t edge = {.project = "test-project", .source_id = caller,
        .target_id = declaration, .type = "CALLS",
        .properties_json = "{\"line\":30,\"call_lines\":[20,30],\"confidence\":1}"};
    cbm_store_insert_edge(store, &edge);
    edge.target_id = definition;
    edge.properties_json = "{\"line\":40,\"call_lines\":[20,40],\"confidence\":1}";
    cbm_store_insert_edge(store, &edge);
    char *text = inspect_test_call(srv,
        "{\"project\":\"test-project\",\"symbol\":\"ns::target\",\"max_bytes\":8000}");
    ASSERT_NOT_NULL(text);
    ASSERT(strlen(text) <= 8000);
    ASSERT_NULL(strstr(text, "\"error\""));
    ASSERT_NOT_NULL(strstr(text, "\"call_lines\":[20,30,40]"));
    ASSERT_NOT_NULL(strstr(text, "\"file\":\"user.c\",\"call_sites\":3"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_caller_file_pages_are_complete) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    for (int i = 300; i >= 0; i--) {
        char name[64], file[128];
        snprintf(name, sizeof(name), "Caller%03d", i);
        snprintf(file, sizeof(file), "users/call_%03d.c", i);
        add_scored_call_edge(store, name, file, 1, "{\"confidence\":1,\"line\":2}");
    }
    add_scored_call_edge(store, "ExtraCaller", "users/call_000.c", 5,
                         "{\"confidence\":1,\"line\":6}");
    int retrieved = 0;
    for (int offset : {0, 200}) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"test-project\",\"symbol\":\"ProcessOrder\","
                 "\"source_lines\":0,\"callers_limit\":0,\"callees_limit\":0,"
                 "\"max_bytes\":100000,\"caller_files_offset\":%d}",
                 offset);
        char *text = inspect_test_call(srv, args);
        ASSERT_NOT_NULL(text);
        yyjson_doc *doc = yyjson_read(text, strlen(text), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "caller_files_total")), 302);
        yyjson_val *files = yyjson_obj_get(root, "caller_files");
        int shown = (int)yyjson_arr_size(files);
        ASSERT_EQ(shown, offset == 0 ? 200 : 102);
        ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "caller_files_shown")), shown);
        ASSERT_EQ(yyjson_get_bool(yyjson_obj_get(root, "caller_files_has_more")), offset == 0);
        for (int i = 0; i < shown; i++) {
            char expected[128];
            if (offset + i == 0) {
                snprintf(expected, sizeof(expected), "main.go");
            } else {
                snprintf(expected, sizeof(expected), "users/call_%03d.c", offset + i - 1);
            }
            yyjson_val *entry = yyjson_arr_get(files, (size_t)i);
            ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(entry, "file")), expected);
            if (offset + i == 1) {
                ASSERT_EQ(yyjson_get_int(yyjson_obj_get(entry, "call_sites")), 2);
            }
        }
        retrieved += shown;
        yyjson_doc_free(doc);
        free(text);
    }
    ASSERT_EQ(retrieved, 302);
    char *text =
        inspect_test_call(srv, "{\"project\":\"test-project\",\"symbol\":\"ProcessOrder\","
                               "\"source_lines\":0,\"callers_limit\":0,\"max_bytes\":1500}");
    ASSERT_NOT_NULL(text);
    ASSERT(strlen(text) <= 1500);
    ASSERT_NOT_NULL(strstr(text, "\"caller_files_total\":302"));
    ASSERT_NOT_NULL(strstr(text, "\"caller_files_has_more\":true"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_metadata_and_errors_obey_byte_budget) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    char name[3000];
    memset(name, 'x', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    inspect_test_node(cbm_mcp_server_store(srv), "Function", name, "test-project.long", "long.c", 1,
                      "{}");
    char args[4000];
    snprintf(args, sizeof(args),
             "{\"project\":\"test-project\",\"symbol\":\"%s\",\"max_bytes\":1500}", name);
    char *text = inspect_test_call(srv, args);
    ASSERT_NOT_NULL(text);
    ASSERT(strlen(text) <= 1500);
    ASSERT_NOT_NULL(strstr(text, "\"metadata_omitted\":true"));
    ASSERT_NOT_NULL(strstr(text, "\"caller_files_total\":0"));
    ASSERT_NOT_NULL(strstr(text, "\"declared_in_total\":0"));
    free(text);
    name[0] = 'y'; // Missing symbol errors must not echo an unbounded name.
    snprintf(args, sizeof(args),
             "{\"project\":\"test-project\",\"symbol\":\"%s\",\"max_bytes\":1500}", name);
    text = inspect_test_call(srv, args);
    ASSERT_NOT_NULL(text);
    ASSERT(strlen(text) <= 1500);
    ASSERT_NOT_NULL(strstr(text, "\"error\""));
    ASSERT_NOT_NULL(strstr(text, "\"truncated\":true"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_one_call) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    add_scored_call_edge(cbm_mcp_server_store(srv), "Dispatch", "svc/dispatch.go", 40,
                         "{\"confidence\":0.42,\"strategy\":\"unique_name\",\"line\":42}");
    add_scored_call_edge(cbm_mcp_server_store(srv), "SuiteCaller", "tests/suite_test.go", 10,
                         "{\"confidence\":0.9,\"strategy\":\"lsp_direct\",\"line\":11}");

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"inspect_symbol\",\"arguments\":{\"project\":\"test-project\","
             "\"symbol\":\"ProcessOrder\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "\"isError\":true"));
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    /* Definition + source head from the fixture file. */
    ASSERT_NOT_NULL(strstr(inner, "\"label\":\"Function\""));
    ASSERT_NOT_NULL(strstr(inner, "func ProcessOrder(id int)"));
    /* Production callers (HandleRequest, Dispatch) vs the test caller. */
    ASSERT_NOT_NULL(strstr(inner, "\"callers_total\":2"));
    ASSERT_NOT_NULL(strstr(inner, "\"related_tests_total\":1"));
    ASSERT_NOT_NULL(strstr(inner, "\"call_lines\":[42]"));
    ASSERT_NOT_NULL(strstr(inner, "\"strategy\":\"unique_name\""));
    /* The complete file rollup names every file, tests flagged. */
    ASSERT_NOT_NULL(strstr(inner, "\"caller_files\""));
    ASSERT_NOT_NULL(strstr(inner, "\"file\":\"tests/suite_test.go\",\"call_sites\":1,\"test\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"callees_total\":0"));
    ASSERT_NOT_NULL(strstr(inner, "\"file_modified_after_index\""));
    free(inner);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_reports_bounded_distinct_call_lines) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    add_scored_call_edge(cbm_mcp_server_store(srv), "Dispatch", "svc/dispatch.go", 40,
                         "{\"confidence\":0.95,\"strategy\":\"lsp_direct\",\"line\":42,"
                         "\"call_lines\":[50,42,41,43,44,45,46,47,48,49,42,0,-1,1.5,\"3\"]}");
    char *text = inspect_test_call(srv,
        "{\"project\":\"test-project\",\"symbol\":\"ProcessOrder\",\"max_bytes\":8000}");
    ASSERT_NOT_NULL(text);
    ASSERT(strlen(text) <= 8000);
    ASSERT_NOT_NULL(strstr(text, "\"call_lines\":[41,42,43,44,45,46,47,48]"));
    ASSERT_NOT_NULL(strstr(text, "\"call_sites_total\":10"));
    ASSERT_NOT_NULL(strstr(text, "\"file\":\"svc/dispatch.go\",\"call_sites\":10"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_accepts_scoped_name) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_node_t m = {0};
    m.project = "test-project";
    m.label = "Method";
    m.name = "Save";
    m.qualified_name = "test-project.pkg.order.Order.Save";
    m.file_path = "main.go";
    m.start_line = 11;
    m.end_line = 13;
    cbm_store_upsert_node(st, &m);

    /* C++-style scoping with more namespace than the graph keeps. */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"inspect_symbol\",\"arguments\":{\"project\":\"test-project\","
             "\"symbol\":\"pkg::order::Order::Save\",\"source_lines\":0}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "test-project.pkg.order.Order.Save"));
    ASSERT_NULL(strstr(resp, "\"isError\":true"));
    free(resp);

    /* trace_path takes the same path. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
             "\"function_name\":\"Order::Save\",\"direction\":\"both\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "function not found"));
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* A path written without the C++ namespace, as QNs were before they had one,
 * still finds the symbol; so does the C++ spelling. */
TEST(tool_symbol_lookup_accepts_a_path_without_the_namespace) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_node_t m = {0};
    m.project = "test-project";
    m.label = "Method";
    m.name = "Open";
    m.qualified_name = "test-project.db.impl.kv.DB.Open";
    m.file_path = "main.go";
    m.start_line = 11;
    m.end_line = 13;
    cbm_store_upsert_node(st, &m);
    static const struct {
        const char *tool;
        const char *key;
        const char *value;
    } asks[] = {
        {"inspect_symbol", "symbol", "impl.DB.Open"},
        {"inspect_symbol", "symbol", "test-project.db.impl.DB.Open"},
        {"inspect_symbol", "symbol", "kv::DB::Open"},
        {"get_code_snippet", "qualified_name", "test-project.db.impl.DB.Open"},
        {"trace_path", "function_name", "db.impl.DB.Open"},
    };
    for (const auto &ask : asks) {
        std::string request =
            std::string("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{") +
            "\"name\":\"" + ask.tool + "\",\"arguments\":{\"project\":\"test-project\",\"" +
            ask.key + "\":\"" + ask.value + "\"}}}";
        char *resp = cbm_mcp_server_handle(srv, request.c_str());
        ASSERT_NOT_NULL(resp);
        const bool found = !strstr(resp, "\"isError\":true") && !strstr(resp, "not found") &&
                           (strcmp(ask.tool, "trace_path") == 0 || strstr(resp, "db.impl.kv.DB.Open"));
        if (!found) {
            printf("    %s %s: %.300s\n", ask.tool, ask.value, resp);
        }
        free(resp);
        ASSERT_TRUE(found);
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_ambiguous_returns_suggestions) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    /* Two same-tier "Run" definitions with equal span: a genuine tie. */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"inspect_symbol\",\"arguments\":{\"project\":\"test-project\","
             "\"symbol\":\"Run\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "ambiguous"));
    ASSERT_NOT_NULL(strstr(resp, "test-project.cmd.worker.Run"));
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* Upstream binds a Python ClassName() call to the class's own __init__; the
 * fork keeps that graph shape and bridges caller queries on the class. */
static void ctor_bridge_call(cbm_store_t *store, int64_t source, int64_t target, int line,
                             const char *strategy) {
    char props[128];
    snprintf(props, sizeof(props), "{\"line\":%d,\"confidence\":0.86,\"strategy\":\"%s\"}", line,
             strategy);
    cbm_edge_t edge = {.project = "test-project",
                       .source_id = source,
                       .target_id = target,
                       .type = "CALLS",
                       .properties_json = props};
    cbm_store_insert_edge(store, &edge);
}

static void ctor_bridge_fixture(cbm_store_t *store) {
    // Python class with its own __init__: construction calls bind to __init__.
    int64_t service = inspect_test_node(store, "Class", "Service", "test-project.pkg.mod.Service",
                                        "pkg/mod.py", 3, "{}");
    int64_t init = inspect_test_node(store, "Method", "__init__",
                                     "test-project.pkg.mod.Service.__init__", "pkg/mod.py", 4, "{}");
    int64_t configure = inspect_test_node(store, "Function", "configure",
                                          "test-project.pkg.mod.configure", "pkg/mod.py", 1, "{}");
    int64_t build = inspect_test_node(store, "Function", "build", "test-project.pkg.mod.build",
                                      "pkg/mod.py", 10, "{}");
    int64_t make = inspect_test_node(store, "Function", "make_service",
                                     "test-project.app.main.make_service", "app/main.py", 5, "{}");
    int64_t legacy = inspect_test_node(store, "Function", "legacy", "test-project.app.old.legacy",
                                       "app/old.py", 2, "{}");
    ctor_bridge_call(store, init, configure, 5, "lsp_direct");
    ctor_bridge_call(store, build, init, 11, "lsp_constructor_init");
    ctor_bridge_call(store, make, init, 6, "lsp_constructor_init");
    // One caller reaching both nodes stays one caller.
    ctor_bridge_call(store, make, service, 7, "lsp_constructor");
    ctor_bridge_call(store, legacy, service, 3, "lsp_constructor");

    // Python class without its own __init__: the edge stays on the Class.
    int64_t plain = inspect_test_node(store, "Class", "Plain", "test-project.pkg.plain.Plain",
                                      "pkg/plain.py", 1, "{}");
    int64_t use_plain = inspect_test_node(store, "Function", "use_plain",
                                          "test-project.pkg.plain.use_plain", "pkg/plain.py", 5,
                                          "{}");
    ctor_bridge_call(store, use_plain, plain, 6, "lsp_constructor");

    // A TypeScript class with a method spelled __init__ is not bridged.
    inspect_test_node(store, "Class", "Widget", "test-project.ui.widget.Widget", "ui/widget.ts", 1,
                      "{}");
    int64_t ts_init = inspect_test_node(store, "Method", "__init__",
                                        "test-project.ui.widget.Widget.__init__", "ui/widget.ts",
                                        2, "{}");
    int64_t render = inspect_test_node(store, "Function", "render", "test-project.ui.app.render",
                                       "ui/app.ts", 3, "{}");
    ctor_bridge_call(store, render, ts_init, 4, "lsp_direct");
}

static char *ctor_bridge_trace(cbm_mcp_server_t *srv, const char *name, const char *direction) {
    char request[1024];
    snprintf(request, sizeof(request),
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_path\",\"arguments\":{\"project\":\"test-project\","
             "\"function_name\":\"%s\",\"direction\":\"%s\",\"depth\":1}}}",
             name, direction);
    char *response = cbm_mcp_server_handle(srv, request);
    char *text = response ? extract_text_content(response) : nullptr;
    free(response);
    return text;
}

TEST(tool_trace_path_python_class_includes_own_init_callers) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    ctor_bridge_fixture(cbm_mcp_server_store(srv));
    char *text = ctor_bridge_trace(srv, "Service", "inbound");
    ASSERT_NOT_NULL(text);
    ASSERT_NULL(strstr(text, "\"error\""));
    ASSERT_NOT_NULL(strstr(text, "\"name\":\"build\""));
    ASSERT_NOT_NULL(strstr(text, "\"name\":\"make_service\""));
    ASSERT_NOT_NULL(strstr(text, "\"name\":\"legacy\""));
    ASSERT_NOT_NULL(strstr(text, "\"file\":\"app/main.py\""));
    ASSERT_NOT_NULL(
        strstr(text, "\"constructor_callers_via\":\"test-project.pkg.mod.Service.__init__\""));
    // make_service reaches both nodes but is listed once.
    const char *first = strstr(text, "\"name\":\"make_service\"");
    ASSERT_NULL(strstr(first + 1, "\"name\":\"make_service\""));
    free(text);

    // Both directions: callers bridge, callees do not walk the __init__ body.
    text = ctor_bridge_trace(srv, "Service", "both");
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"name\":\"build\""));
    ASSERT_NOT_NULL(strstr(text, "\"constructor_callers_via\""));
    ASSERT_NULL(strstr(text, "configure"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_trace_path_constructor_bridge_scope) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    ctor_bridge_fixture(cbm_mcp_server_store(srv));
    // Outbound is unchanged: no marker, no __init__ callees.
    char *text = ctor_bridge_trace(srv, "Service", "outbound");
    ASSERT_NOT_NULL(text);
    ASSERT_NULL(strstr(text, "constructor_callers_via"));
    ASSERT_NULL(strstr(text, "configure"));
    free(text);
    // No own __init__: the Class edge alone, no marker.
    text = ctor_bridge_trace(srv, "Plain", "inbound");
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"name\":\"use_plain\""));
    ASSERT_NULL(strstr(text, "constructor_callers_via"));
    free(text);
    // Not Python: the __init__ method's callers stay its own.
    text = ctor_bridge_trace(srv, "Widget", "inbound");
    ASSERT_NOT_NULL(text);
    ASSERT_NULL(strstr(text, "render"));
    ASSERT_NULL(strstr(text, "constructor_callers_via"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* include_overrides fixture (upstream #1271): run_local calls two contracts.
 * LocalProcessor.process is overridden by Alpha and Beta, and Alpha's by
 * Gamma -- two levels, since an OVERRIDE edge points at the nearest declaring
 * ancestor only. A test-file Mock overrides the contract too, and so does an
 * infra Variable (a tfvars/kustomize-style OVERRIDE). Sink.write has one
 * implementation. Other.process is never called, so its implementation never
 * appears. */
static int64_t ov_node(cbm_store_t *store, const char *project, const char *label, const char *name,
                       const char *qn, const char *file) {
    cbm_node_t n = {.project = project,
                    .label = label,
                    .name = name,
                    .qualified_name = qn,
                    .file_path = file,
                    .start_line = 1,
                    .end_line = 3};
    return cbm_store_upsert_node(store, &n);
}

static bool ov_edge(cbm_store_t *store, const char *project, int64_t src, int64_t dst,
                    const char *type, const char *props = nullptr) {
    cbm_edge_t e = {.project = project,
                    .source_id = src,
                    .target_id = dst,
                    .type = type,
                    .properties_json = props};
    return src > 0 && dst > 0 && cbm_store_insert_edge(store, &e) > 0;
}

static cbm_mcp_server_t *ov_fixture(void) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *p = "dispatch-fixture";
    cbm_mcp_server_set_project(srv, p);
    if (cbm_store_upsert_project(st, p, "/tmp/dispatch-fixture") != CBM_STORE_OK) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    const char *src = "src/fixture.py";
    int64_t caller = ov_node(st, p, "Function", "run_local", "dispatch_fixture.run_local", src);
    int64_t contract =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalProcessor.process", src);
    int64_t sink = ov_node(st, p, "Method", "write", "dispatch_fixture.Sink.write", src);
    int64_t alpha =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalAlphaProcessor.process", src);
    int64_t beta =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalBetaProcessor.process", src);
    int64_t gamma =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalGammaProcessor.process", src);
    int64_t mock = ov_node(st, p, "Method", "process",
                           "dispatch_fixture.tests.MockProcessor.process", "tests/test_fixture.py");
    int64_t var =
        ov_node(st, p, "Variable", "process", "dispatch_fixture.env.process", "env/prod.tfvars");
    int64_t file_sink = ov_node(st, p, "Method", "write", "dispatch_fixture.FileSink.write", src);
    int64_t other = ov_node(st, p, "Method", "process", "dispatch_fixture.Other.process", src);
    int64_t other_impl =
        ov_node(st, p, "Method", "process", "dispatch_fixture.OtherImpl.process", src);
    bool ok =
        ov_edge(st, p, caller, contract, "CALLS") && ov_edge(st, p, caller, sink, "CALLS") &&
        ov_edge(st, p, alpha, contract, "OVERRIDE") && ov_edge(st, p, beta, contract, "OVERRIDE") &&
        ov_edge(st, p, gamma, alpha, "OVERRIDE") && ov_edge(st, p, mock, contract, "OVERRIDE") &&
        ov_edge(st, p, var, contract, "OVERRIDE") && ov_edge(st, p, file_sink, sink, "OVERRIDE") &&
        ov_edge(st, p, other_impl, other, "OVERRIDE");
    if (!ok) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    return srv;
}

/* One outbound trace_path call; `extra` is appended to the arguments. */
static char *ov_trace_fn(cbm_mcp_server_t *srv, const char *project, const char *fn,
                         const char *extra) {
    char args[640];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"function_name\":\"%s\",\"direction\":\"outbound\","
             "\"depth\":1%s}",
             project, fn, extra);
    char *response = cbm_mcp_handle_tool(srv, "trace_path", args);
    char *inner = extract_text_content(response);
    free(response);
    return inner;
}

static char *ov_trace(cbm_mcp_server_t *srv, const char *extra) {
    return ov_trace_fn(srv, "dispatch-fixture", "run_local", extra);
}

/* The implementations listed for one contract in possible_callees. */
static yyjson_val *ov_implementations(yyjson_val *possible, const char *contract) {
    size_t i;
    size_t max;
    yyjson_val *entry;
    yyjson_arr_foreach(possible, i, max, entry) {
        const char *name = yyjson_get_str(yyjson_obj_get(entry, "contract"));
        if (name && strcmp(name, contract) == 0) {
            return yyjson_obj_get(entry, "implementations");
        }
    }
    return NULL;
}

static bool ov_lists(yyjson_val *implementations, const char *qn) {
    size_t i;
    size_t max;
    yyjson_val *impl;
    yyjson_arr_foreach(implementations, i, max, impl) {
        if (yyjson_is_str(impl) && strcmp(yyjson_get_str(impl), qn) == 0) {
            return true;
        }
    }
    return false;
}

/* include_overrides lists possible runtime implementations apart from the
 * declared CALLS targets, which stay what they are; nothing is written to the
 * index, and without the flag the response is the one before it existed. */
TEST(tool_trace_path_possible_callees_stay_apart_from_calls) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    char *inner = ov_trace(srv, ",\"include_overrides\":true");
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(root, "callees")), 2);
    yyjson_val *possible = yyjson_obj_get(root, "possible_callees");
    ASSERT_TRUE(yyjson_is_arr(possible));
    ASSERT_EQ(yyjson_arr_size(possible), 2);
    yyjson_val *processors =
        ov_implementations(possible, "dispatch_fixture.LocalProcessor.process");
    ASSERT_NOT_NULL(processors);
    ASSERT_TRUE(ov_lists(processors, "dispatch_fixture.LocalAlphaProcessor.process"));
    ASSERT_TRUE(ov_lists(processors, "dispatch_fixture.LocalBetaProcessor.process"));
    yyjson_val *sinks = ov_implementations(possible, "dispatch_fixture.Sink.write");
    ASSERT_NOT_NULL(sinks);
    ASSERT_EQ(yyjson_arr_size(sinks), 1);
    ASSERT_TRUE(ov_lists(sinks, "dispatch_fixture.FileSink.write"));
    ASSERT_NULL(strstr(inner, "dispatch_fixture.OtherImpl.process"));
    ASSERT_EQ(cbm_store_count_edges_by_type(st, "dispatch-fixture", "CALLS"), 2);
    ASSERT_EQ(cbm_store_count_edges_by_type(st, "dispatch-fixture", "OVERRIDE"), 7);
    yyjson_doc_free(doc);
    free(inner);

    char *by_default = ov_trace(srv, "");
    char *off = ov_trace(srv, ",\"include_overrides\":false");
    ASSERT_NOT_NULL(by_default);
    ASSERT_NOT_NULL(off);
    ASSERT_NULL(strstr(by_default, "possible_callees"));
    ASSERT_STR_EQ(by_default, off);
    free(by_default);
    free(off);
    /* Inbound has no callees to dispatch: no section either. */
    char *response = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"dispatch-fixture\",\"function_name\":\"Sink.write\","
        "\"direction\":\"inbound\",\"depth\":1,\"include_overrides\":true}");
    char *inbound = extract_text_content(response);
    free(response);
    ASSERT_NOT_NULL(inbound);
    ASSERT_NOT_NULL(strstr(inbound, "\"name\":\"run_local\""));
    ASSERT_NULL(strstr(inbound, "possible_callees"));
    free(inbound);
    cbm_mcp_server_free(srv);
    PASS();
}

/* An OVERRIDE edge names the nearest declaring ancestor only, so the walk is
 * transitive: Gamma overrides Alpha, which overrides the contract, and Gamma
 * is a possible callee of the contract too. */
TEST(tool_trace_path_possible_callees_follow_the_hierarchy) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    char *inner = ov_trace(srv, ",\"include_overrides\":true");
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *possible = yyjson_obj_get(yyjson_doc_get_root(doc), "possible_callees");
    yyjson_val *processors =
        ov_implementations(possible, "dispatch_fixture.LocalProcessor.process");
    ASSERT_NOT_NULL(processors);
    ASSERT_TRUE(ov_lists(processors, "dispatch_fixture.LocalGammaProcessor.process"));
    ASSERT_EQ(yyjson_arr_size(processors), 3);
    yyjson_doc_free(doc);
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Test-file implementations follow include_tests like every trace row; an
 * OVERRIDE edge from something that is not callable (a tfvars variable) is
 * never a possible callee. */
TEST(tool_trace_path_possible_callees_filter_tests_and_non_callables) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    const char *mock = "dispatch_fixture.tests.MockProcessor.process";
    const char *var = "dispatch_fixture.env.process";
    char *inner = ov_trace(srv, ",\"include_overrides\":true");
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, mock));
    ASSERT_NULL(strstr(inner, var));
    free(inner);
    inner = ov_trace(srv, ",\"include_overrides\":true,\"include_tests\":true");
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *possible = yyjson_obj_get(yyjson_doc_get_root(doc), "possible_callees");
    yyjson_val *processors =
        ov_implementations(possible, "dispatch_fixture.LocalProcessor.process");
    ASSERT_NOT_NULL(processors);
    ASSERT_TRUE(ov_lists(processors, mock));
    ASSERT_FALSE(ov_lists(processors, var));
    ASSERT_EQ(yyjson_arr_size(processors), 4);
    yyjson_doc_free(doc);
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Only a call through an instance receiver can run an override. A super()
 * call is bound to the parent, a call on a freshly constructed object runs
 * that class's own method, and a C++ qualified call (`Base::m`,
 * `obj.Base::m`) names its target, so none of them lists implementations; a
 * self call and a C++ call through a pointer (`p->m`) do. */
TEST(tool_trace_path_possible_callees_only_for_dispatching_calls) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *p = "dispatch-fixture";
    const char *src = "src/fixture.py";
    cbm_node_t contract = {0};
    ASSERT_EQ(
        cbm_store_find_node_by_qn(st, p, "dispatch_fixture.LocalProcessor.process", &contract),
        CBM_STORE_OK);
    static const struct {
        const char *caller;
        const char *callee;
        bool lists;
    } cases[] = {
        {"reset_local", "super().process", false},
        {"build_local", "ProcessorFactory().process", false},
        {"base_local", "LocalProcessor::process", false},
        {"qualified_local", "obj.LocalProcessor::process", false},
        {"new_local", "new LocalProcessor().process", false},
        {"step_local", "self.process", true},
        {"arrow_local", "ptr->process", true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char qn[96];
        snprintf(qn, sizeof(qn), "dispatch_fixture.%s", cases[i].caller);
        int64_t caller = ov_node(st, p, "Function", cases[i].caller, qn, src);
        ASSERT_GT(caller, 0);
        char props[128];
        snprintf(props, sizeof(props), "{\"callee\":\"%s\"}", cases[i].callee);
        ASSERT_TRUE(ov_edge(st, p, caller, contract.id, "CALLS", props));
        char *inner = ov_trace_fn(srv, p, cases[i].caller, ",\"include_overrides\":true");
        ASSERT_NOT_NULL(inner);
        yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(root, "callees")), 1);
        yyjson_val *possible = yyjson_obj_get(root, "possible_callees");
        ASSERT_TRUE(yyjson_is_arr(possible));
        ASSERT_EQ(yyjson_arr_size(possible), cases[i].lists ? 1U : 0U);
        yyjson_doc_free(doc);
        free(inner);
    }
    cbm_node_free_fields(&contract);
    cbm_mcp_server_free(srv);
    PASS();
}

/* possible_callees is optional output: over max_bytes it yields before any
 * graph row and says so, instead of failing the whole trace. */
TEST(tool_trace_path_possible_callees_yield_first_under_budget) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *p = "override-budget";
    cbm_mcp_server_set_project(srv, p);
    ASSERT_EQ(cbm_store_upsert_project(st, p, "/tmp/override-budget"), CBM_STORE_OK);
    int64_t hub = ov_node(st, p, "Function", "hub", "override_budget.hub", "src/hub.py");
    int64_t base = ov_node(st, p, "Method", "run", "override_budget.Base.run", "src/hub.py");
    ASSERT_TRUE(ov_edge(st, p, hub, base, "CALLS"));
    enum { IMPLEMENTATIONS = 60 };
    for (int i = 0; i < IMPLEMENTATIONS; i++) {
        char qn[160];
        snprintf(qn, sizeof(qn),
                 "override_budget.implementations.with.a.rather.long.package.path.Impl%02d.run", i);
        int64_t impl = ov_node(st, p, "Method", "run", qn, "src/impls.py");
        ASSERT_TRUE(ov_edge(st, p, impl, base, "OVERRIDE"));
    }
    char *inner = ov_trace_fn(srv, p, "hub", ",\"include_overrides\":true,\"max_bytes\":1500");
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "Impl00.run"));
    ASSERT_NULL(strstr(inner, "trace exceeds max_bytes"));
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_NULL(yyjson_obj_get(root, "possible_callees"));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "possible_callees_omitted")));
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(root, "callees")), 1);
    yyjson_doc_free(doc);
    free(inner);
    /* With room, every implementation is listed and nothing is omitted. */
    inner = ov_trace_fn(srv, p, "hub", ",\"include_overrides\":true,\"max_bytes\":60000");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "Impl59.run"));
    ASSERT_NULL(strstr(inner, "possible_callees_omitted"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_inspect_symbol_python_class_includes_own_init_callers) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    ctor_bridge_fixture(cbm_mcp_server_store(srv));
    char *text = inspect_test_call(
        srv, "{\"project\":\"test-project\",\"symbol\":\"Service\",\"source_lines\":0}");
    ASSERT_NOT_NULL(text);
    ASSERT_NULL(strstr(text, "\"error\""));
    ASSERT_NOT_NULL(strstr(text, "\"label\":\"Class\""));
    ASSERT_NOT_NULL(strstr(text, "\"callers_total\":3"));
    ASSERT_NOT_NULL(strstr(text, "\"caller_files_total\":3"));
    ASSERT_NOT_NULL(strstr(text, "\"file\":\"app/main.py\",\"call_sites\":2"));
    ASSERT_NOT_NULL(strstr(text, "\"file\":\"pkg/mod.py\",\"call_sites\":1"));
    ASSERT_NOT_NULL(
        strstr(text, "\"constructor_callers_via\":\"test-project.pkg.mod.Service.__init__\""));
    ASSERT_NOT_NULL(strstr(text, "\"callees_total\":0"));
    free(text);
    // Pages walk the merged set: callers sort by file, so offset 2 is pkg/mod.py.
    text = inspect_test_call(srv, "{\"project\":\"test-project\",\"symbol\":\"Service\","
                                  "\"source_lines\":0,\"callers_limit\":1,\"callers_offset\":2}");
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"callers_total\":3"));
    ASSERT_NOT_NULL(strstr(text, "\"qualified_name\":\"test-project.pkg.mod.build\""));
    ASSERT_NOT_NULL(strstr(text, "\"callers_has_more\":false"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_inspect_symbol_constructor_bridge_scope) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    ctor_bridge_fixture(cbm_mcp_server_store(srv));
    char *text = inspect_test_call(
        srv, "{\"project\":\"test-project\",\"symbol\":\"Plain\",\"source_lines\":0}");
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"callers_total\":1"));
    ASSERT_NULL(strstr(text, "constructor_callers_via"));
    free(text);
    text = inspect_test_call(
        srv, "{\"project\":\"test-project\",\"symbol\":\"Widget\",\"source_lines\":0}");
    ASSERT_NOT_NULL(text);
    ASSERT_NOT_NULL(strstr(text, "\"callers_total\":0"));
    ASSERT_NULL(strstr(text, "render"));
    ASSERT_NULL(strstr(text, "constructor_callers_via"));
    free(text);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_search_code_max_bytes_truncates_with_continuation) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_code\",\"arguments\":{\"project\":\"test-project\","
             "\"pattern\":\"func\",\"mode\":\"full\",\"limit\":10,\"max_bytes\":300}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"truncated\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"continuation\""));
    /* Totals stay exact even when the list is cut. */
    ASSERT_NOT_NULL(strstr(inner, "\"total_results\":"));
    free(inner);

    /* Budget off: nothing is cut. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_code\",\"arguments\":{\"project\":\"test-project\","
             "\"pattern\":\"func\",\"mode\":\"full\",\"max_bytes\":0}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "\"truncated\":true"));
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* A missing project resolves from cwd; an unknown one is answered for the
 * cwd project with a project_note (10-12% of graph calls failed on guessed
 * names in two agent studies). */
TEST(tool_project_resolves_from_cwd) {
#ifdef _WIN32
    /* chdir/realpath-driven; the resolution code is exercised on POSIX CI. */
    PASS();
#else
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm_cwd_cache_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char repo[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm_cwd_repo_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char *pname = cbm_project_name_from_path(repo);
    ASSERT_NOT_NULL(pname);
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, pname);
    cbm_store_t *st = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(st);
    cbm_store_upsert_project(st, pname, repo);
    cbm_node_t n = {0};
    n.project = pname;
    n.label = "Function";
    n.name = "CwdProbe";
    n.qualified_name = "x.CwdProbe";
    n.file_path = "a.go";
    n.start_line = 1;
    n.end_line = 2;
    cbm_store_upsert_node(st, &n);
    cbm_store_close(st);

    char old_cwd[1024];
    ASSERT_NOT_NULL(getcwd(old_cwd, sizeof(old_cwd)));
    ASSERT_EQ(chdir(repo), 0);
    cbm_mcp_reset_cwd_project_cache();
    ASSERT_NOT_NULL(cbm_mcp_cwd_project());
    ASSERT_STR_EQ(cbm_mcp_cwd_project(), pname);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    /* 1. No project argument at all. */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_graph\",\"arguments\":{\"name_pattern\":\"^CwdProbe$\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"CwdProbe\""));
    ASSERT_NULL(strstr(resp, "project_note"));
    free(resp);
    /* 2. A guessed name that exists nowhere: answered, and it says so. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_graph\",\"arguments\":{\"project\":\"totally-wrong\","
             "\"name_pattern\":\"^CwdProbe$\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"CwdProbe\""));
    ASSERT_NOT_NULL(strstr(resp, "project_note"));
    ASSERT_NOT_NULL(strstr(resp, "totally-wrong"));
    free(resp);
    /* 3. Destructive tools never substitute. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"delete_project\",\"arguments\":{\"project\":\"totally-wrong\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "project_note"));
    free(resp);
    /* 4. An explicit path is never second-guessed either. */
    char path_req[700];
    snprintf(path_req, sizeof(path_req),
             "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"search_graph\",\"arguments\":{\"project\":\"%s/nowhere\","
             "\"name_pattern\":\"^CwdProbe$\"}}}",
             repo);
    resp = cbm_mcp_server_handle(srv, path_req);
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "project_note"));
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    free(resp);
    cbm_mcp_server_free(srv);

    /* 5. A project indexed under a CUSTOM name resolves through the memo's
     * root_path (the path-derived name matches no file). */
    char repo2[256];
    snprintf(repo2, sizeof(repo2), "/tmp/cbm_cwd_custom_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo2));
    char db2[512];
    snprintf(db2, sizeof(db2), "%s/custom-proj.db", cache);
    cbm_store_t *st2 = cbm_store_open_path(db2);
    ASSERT_NOT_NULL(st2);
    cbm_store_upsert_project(st2, "custom-proj", repo2);
    cbm_store_close(st2);
    cbm_store_meta_db_t *meta = cbm_store_meta_open();
    ASSERT_NOT_NULL(meta);
    cbm_file_gen_t gen2;
    ASSERT_TRUE(cbm_file_generation(db2, &gen2));
    cbm_store_meta_row_t mrow;
    cbm_store_meta_row_init(&mrow, db2, &gen2);
    snprintf(mrow.project, sizeof(mrow.project), "custom-proj");
    /* index_repository records the CANONICAL root (realpath); getcwd returns
     * the same form (/tmp is a symlink to /private/tmp on macOS). */
    char *repo2_real = realpath(repo2, NULL);
    ASSERT_NOT_NULL(repo2_real);
    snprintf(mrow.root_path, sizeof(mrow.root_path), "%s", repo2_real);
    free(repo2_real);
    ASSERT_TRUE(cbm_store_meta_put(meta, &mrow));
    cbm_store_meta_close(meta);
    ASSERT_EQ(chdir(repo2), 0);
    cbm_mcp_reset_cwd_project_cache();
    ASSERT_NOT_NULL(cbm_mcp_cwd_project());
    ASSERT_STR_EQ(cbm_mcp_cwd_project(), "custom-proj");
    cbm_unlink(db2);
    cbm_rmdir(repo2);

    ASSERT_EQ(chdir(old_cwd), 0);
    cbm_mcp_reset_cwd_project_cache();
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    cbm_unlink(db_path);
    char config_db[512];
    snprintf(config_db, sizeof(config_db), "%s/_config.db", cache);
    cbm_unlink(config_db);
    cbm_rmdir(cache);
    cbm_rmdir(repo);
    free(pname);
    PASS();
#endif
}

#ifndef _WIN32
#include <cli/cli.h>
#include <watcher/watcher.h>

/* A server started in a subdirectory of an indexed checkout takes that
 * project as its session: the watcher registers it under its root, and with
 * auto_index on the subdirectory is not indexed as a second project. */
TEST(session_in_subdirectory_uses_indexed_ancestor) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm_subdir_cache_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char made[256];
    snprintf(made, sizeof(made), "/tmp/cbm_subdir_repo_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(made));
    char *repo = realpath(made, NULL); /* the canonical root index_repository records */
    ASSERT_NOT_NULL(repo);
    char sub[512];
    snprintf(sub, sizeof(sub), "%s/src", repo);
    ASSERT_TRUE(cbm_mkdir_p(sub, 0755));
    char src_file[600];
    snprintf(src_file, sizeof(src_file), "%s/a.py", sub);
    ASSERT_EQ(th_write_file(src_file, "def sub_fn():\n    return 1\n"), 0);

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    const char *saved_upd = getenv("CBM_UPDATE_CHECK");
    char *saved_upd_copy = saved_upd ? strdup(saved_upd) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    cbm_setenv("CBM_UPDATE_CHECK", "0", 1);

    char *pname = cbm_project_name_from_path(repo);
    char *sub_name = cbm_project_name_from_path(sub);
    ASSERT_NOT_NULL(pname);
    ASSERT_NOT_NULL(sub_name);
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, pname);
    cbm_store_t *st = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(st);
    cbm_store_upsert_project(st, pname, repo);
    cbm_store_close(st);
    char sub_db[512];
    snprintf(sub_db, sizeof(sub_db), "%s/%s.db", cache, sub_name);

    cbm_config_t *cfg = cbm_config_open(cache);
    ASSERT_NOT_NULL(cfg);
    ASSERT_EQ(cbm_config_set(cfg, CBM_CONFIG_AUTO_INDEX, "true"), 0);

    char old_cwd[1024];
    ASSERT_NOT_NULL(getcwd(old_cwd, sizeof(old_cwd)));
    ASSERT_EQ(chdir(sub), 0);
    cbm_mcp_reset_cwd_project_cache();

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_mcp_server_set_config(srv, cfg);
    cbm_watcher_t *w = cbm_watcher_new(NULL, NULL, NULL);
    cbm_mcp_server_set_watcher(srv, w);
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
             "\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
             "\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}");
    ASSERT_NOT_NULL(resp);
    free(resp);
    cbm_mcp_server_join_threads(srv); /* an auto-index, had one started */
    bool watched = cbm_watcher_is_watched(w, pname);
    int watch_count = cbm_watcher_watch_count(w);
    bool second_db = cbm_file_exists(sub_db);
    cbm_mcp_server_set_watcher(srv, NULL);
    cbm_mcp_server_set_config(srv, NULL);
    cbm_mcp_server_free(srv);
    cbm_watcher_free(w);
    cbm_config_close(cfg);

    ASSERT_EQ(chdir(old_cwd), 0);
    cbm_mcp_reset_cwd_project_cache();
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    if (saved_upd_copy) {
        cbm_setenv("CBM_UPDATE_CHECK", saved_upd_copy, 1);
        free(saved_upd_copy);
    } else {
        cbm_unsetenv("CBM_UPDATE_CHECK");
    }
    th_rmtree(cache);
    th_rmtree(repo);
    free(repo);
    free(pname);
    free(sub_name);

    ASSERT_TRUE(watched);
    ASSERT_EQ(watch_count, 1);
    ASSERT_FALSE(second_db);
    PASS();
}
#endif

#ifndef _WIN32
/* Child of delete_path_arg_does_not_scope_later_calls: marks the process as
 * the supervising host (irreversible, hence the fork). 0 = pass. */
static int expected_root_leak_check(const char *cache) {
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/leak-proj.db", cache);
    cbm_store_t *st = cbm_store_open_path(db_path);
    if (!st) {
        return 2;
    }
    cbm_store_upsert_project(st, "leak-proj", cache);
    cbm_node_t n = {0};
    n.project = "leak-proj";
    n.label = "Function";
    n.name = "LeakProbe";
    n.qualified_name = "leak-proj.LeakProbe";
    n.file_path = "a.go";
    n.start_line = 1;
    n.end_line = 2;
    cbm_store_upsert_node(st, &n);
    cbm_store_close(st);

    cbm_unsetenv("CBM_TOOL_SUPERVISOR");
    cbm_index_supervisor_mark_host(); /* delete_project takes the wrapped path */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return 3;
    }
    /* The pipeline lock is held, so the wrapped delete answers "busy" without
     * spawning a worker; its project argument (a path) was read before that. */
    cbm_pipeline_lock();
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"delete_project\",\"arguments\":{\"project\":\"/nonexistent/elsewhere\"}}}");
    cbm_pipeline_unlock();
    bool busy = resp && strstr(resp, "cannot run while indexing") != NULL;
    free(resp);
    if (!busy) {
        cbm_mcp_server_free(srv);
        return 4;
    }
    /* A later in-process call for a project indexed from another directory
     * must not be scoped to that path. */
    resp = cbm_mcp_handle_tool(srv, "search_graph",
                               "{\"project\":\"leak-proj\",\"name_pattern\":\"LeakProbe\"}");
    bool found = resp && strstr(resp, "LeakProbe") != NULL && !strstr(resp, "not found");
    free(resp);
    cbm_mcp_server_free(srv);
    return found ? 0 : 5;
}

TEST(delete_path_arg_does_not_scope_later_calls) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s", th_mktempdir("cbm_rootleak"));
    ASSERT_TRUE(cache[0] != '\0');
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(60);
        _exit(expected_root_leak_check(cache));
    }
    ASSERT_TRUE(pid > 0);
    int status = 0;
    (void)waitpid(pid, &status, 0);
    th_rmtree(cache);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    PASS();
}
#endif

/* A tool call leaves no statement of the server's cached store holding a
 * read open: an idle connection would otherwise keep its read snapshot until
 * the next request, and block a WAL reset (after a cache restore) for as
 * long as the client stays quiet. */
TEST(tool_call_ends_reads_on_cached_store) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s", th_mktempdir("cbm_endreads"));
    ASSERT_TRUE(cache[0] != '\0');
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/endreads-proj.db", cache);
    cbm_store_t *st = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(st);
    cbm_store_upsert_project(st, "endreads-proj", cache);
    for (int i = 0; i < 5; i++) {
        char name[32];
        char qn[64];
        snprintf(name, sizeof(name), "EndReads%d", i);
        snprintf(qn, sizeof(qn), "endreads-proj.%s", name);
        cbm_node_t n = {0};
        n.project = "endreads-proj";
        n.label = "Function";
        n.name = name;
        n.qualified_name = qn;
        n.file_path = "a.go";
        n.start_line = i + 1;
        n.end_line = i + 1;
        cbm_store_upsert_node(st, &n);
    }
    cbm_store_close(st);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    const char *calls[][2] = {
        {"search_graph", "{\"project\":\"endreads-proj\",\"name_pattern\":\"EndReads\",\"limit\":1}"},
        {"index_status", "{\"project\":\"endreads-proj\"}"},
        {"get_architecture", "{\"project\":\"endreads-proj\"}"},
    };
    int busy = 0;
    bool had_store = false;
    for (auto &call : calls) {
        char *resp = cbm_mcp_handle_tool(srv, call[0], call[1]);
        ASSERT_NOT_NULL(resp);
        free(resp);
        cbm_store_t *cached = cbm_mcp_server_store(srv);
        sqlite3 *db = cached ? cbm_store_get_db(cached) : NULL;
        had_store = had_store || db != NULL;
        for (sqlite3_stmt *s = db ? sqlite3_next_stmt(db, NULL) : NULL; s;
             s = sqlite3_next_stmt(db, s)) {
            busy += sqlite3_stmt_busy(s) ? 1 : 0;
        }
    }
    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(cache);
    ASSERT_TRUE(had_store);
    ASSERT_EQ(busy, 0);
    PASS();
}

TEST(hook_edit_impact_note) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    add_scored_call_edge(cbm_mcp_server_store(srv), "Dispatch", "svc/dispatch.go", 40,
                         "{\"confidence\":0.42,\"strategy\":\"unique_name\",\"line\":42}");
    add_scored_call_edge(cbm_mcp_server_store(srv), "SuiteCaller", "tests/suite_test.go", 10,
                         "{\"line\":11}");

    bool resolved = false;
    char *note = cbm_mcp_edit_impact_note(srv, "test-project", "main.go", &resolved);
    ASSERT_TRUE(resolved);
    ASSERT_NOT_NULL(note);
    /* Callers inside the edited file (HandleRequest -> ProcessOrder) are not
     * impact; the two external callers are, one of them a test. */
    ASSERT_NOT_NULL(strstr(note, "main.go defines"));
    ASSERT_NOT_NULL(strstr(note, "Direct callers outside this file: 2 in 2 file(s), 1 in tests"));
    ASSERT_NOT_NULL(strstr(note, "ProcessOrder <- 2"));
    free(note);

    /* Unknown project: not resolved, no note. */
    resolved = true;
    note = cbm_mcp_edit_impact_note(srv, "no-such-project", "main.go", &resolved);
    ASSERT_NULL(note);
    ASSERT_FALSE(resolved);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

#include <watcher/watcher.h>
#include <sqlite3.h>
#include <string>

struct deletion_cache_env {
    char *old = getenv("CBM_CACHE_DIR") ? strdup(getenv("CBM_CACHE_DIR")) : NULL;
    explicit deletion_cache_env(const char *path) { cbm_setenv("CBM_CACHE_DIR", path, 1); }
    ~deletion_cache_env() {
        if (old) { cbm_setenv("CBM_CACHE_DIR", old, 1); free(old); }
        else { cbm_unsetenv("CBM_CACHE_DIR"); }
    }
};
static std::string deletion_file_bytes(const std::string& path) {
    FILE *file = cbm_fopen(path.c_str(), "rb");
    if (!file) { return "<missing>"; }
    std::string result;
    char chunk[1024];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), file)) != 0) { result.append(chunk, n); }
    fclose(file);
    return result;
}

TEST(mcp_delete_busy_preserves_explicit_target) {
    char root[256] = "/tmp/cbm_delete_lease_XXXXXX";
    ASSERT(cbm_mkdtemp(root));
    deletion_cache_env env(root);
    std::string db = std::string(root) + "/explicit-target.db";
    const char *suffixes[] = {"", "-wal", "-shm"};
    const char *values[] = {"keep db", "keep wal", "keep shm"};
    for (int i = 0; i < 3; ++i) { ASSERT_EQ(th_write_file((db + suffixes[i]).c_str(), values[i]), 0); }
    cbm_db_lease_t *lease = NULL;
    ASSERT_EQ(cbm_db_lease_try_acquire(db.c_str(), &lease), 0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_watcher_t *watcher = cbm_watcher_new(NULL, NULL, NULL);
    cbm_watcher_watch(watcher, "explicit-target", root);
    cbm_mcp_server_set_watcher(srv, watcher);
    char *result = cbm_mcp_handle_tool(srv, "delete_project", "{\"project\":\"explicit-target\"}");
    ASSERT(cbm_mcp_result_is_index_busy(result));
    yyjson_doc *doc = yyjson_read(result, strlen(result), 0);
    ASSERT(doc);
    yyjson_val *payload = yyjson_obj_get(yyjson_doc_get_root(doc), "structuredContent");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(payload, "project")), "explicit-target");
    yyjson_doc_free(doc);
    free(result);
    ASSERT_EQ(cbm_watcher_watch_count(watcher), 1);
    for (int i = 0; i < 3; ++i) { ASSERT(deletion_file_bytes(db + suffixes[i]) == values[i]); }
    // Wrong explicit project must never substitute the watched/current target.
    result = cbm_mcp_handle_tool(srv, "delete_project", "{\"project\":\"wrong-target\"}");
    ASSERT(result && strstr(result, "not_found"));
    free(result);
    ASSERT(deletion_file_bytes(db) == values[0]);
    cbm_db_lease_release(lease);
    result = cbm_mcp_handle_tool(srv, "delete_project", "{\"project\":\"explicit-target\"}");
    ASSERT(result && strstr(result, "deleted"));
    free(result);
    for (const char *suffix : suffixes) { ASSERT(!cbm_is_regular_file((db + suffix).c_str())); }
    ASSERT(cbm_is_regular_file((db + ".index.lock").c_str()));
    ASSERT_EQ(cbm_watcher_watch_count(watcher), 0);
    cbm_mcp_server_set_watcher(srv, NULL);
    cbm_mcp_server_free(srv);
    cbm_watcher_free(watcher);
    th_rmtree(root);
    PASS();
}

static std::string mcp_tool_text(cbm_mcp_server_t *srv, const char *tool, const std::string &args) {
    char *raw = cbm_mcp_handle_tool(srv, tool, args.c_str());
    std::string text = raw ? raw : "";
    free(raw);
    return text;
}

/* Upstream #1578: indexing B under a name that is A's replaced A's graph and
 * dropped its ADR. It is refused; the same directory, another checkout of the
 * same repository, a free name and a damaged database are not. */
TEST(mcp_index_name_of_another_root_is_refused_issue1578) {
    char *made = th_mktempdir("cbm_name_owner");
    ASSERT_NOT_NULL(made);
    std::string base = made;
    std::string cache = base + "/cache";
    ASSERT_EQ(th_mkdir_p(cache.c_str()), 0);
    deletion_cache_env env(cache.c_str());
    std::string a = base + "/a";
    std::string b = base + "/b";
    ASSERT_EQ(th_write_file((a + "/m.py").c_str(), "def from_a():\n    return 1\n"), 0);
    ASSERT_EQ(th_write_file((a + "/pkg/p.py").c_str(), "def from_pkg():\n    return 1\n"), 0);
    ASSERT_EQ(th_write_file((b + "/m.py").c_str(), "def from_b():\n    return 1\n"), 0);
    ASSERT_EQ(dc1363_git_init(a.c_str()), 0);
    ASSERT_EQ(dc1363_git_init(b.c_str()), 0);
    std::string wt = base + "/a-side";
    ASSERT_EQ(system(("git -C \"" + a + "\" worktree add -q -b side \"" + wt + "\"").c_str()), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    auto index = [srv](const std::string &root, const char *name) {
        return mcp_tool_text(srv, "index_repository",
                             "{\"repo_path\":\"" + root + "\",\"name\":\"" + name + "\"}");
    };
    auto has = [](const std::string &text, const char *what) {
        return text.find(what) != std::string::npos;
    };
    const std::string shared = "{\"project\":\"shared\"";
    ASSERT(has(index(a, "shared"), "indexed"));
    ASSERT(!has(mcp_tool_text(srv, "manage_adr",
                              shared + ",\"mode\":\"update\",\"content\":\"ADR-OF-A\"}"),
                "\"isError\":true"));

    std::string refused = index(b, "shared");
    ASSERT(has(refused, "\"isError\":true"));
    ASSERT(has(refused, "already indexes"));
    ASSERT(has(refused, "delete_project"));
    ASSERT(has(refused, "also deletes its ADR"));
    /* A subdirectory of the same repository is another project. */
    ASSERT(has(index(a + "/pkg", "shared"), "already indexes"));
    ASSERT(has(mcp_tool_text(srv, "search_graph", shared + ",\"name_pattern\":\"from_a\"}"),
               "shared.m.from_a"));
    ASSERT(has(mcp_tool_text(srv, "manage_adr", shared + ",\"mode\":\"get\"}"), "ADR-OF-A"));

    ASSERT(has(index(b, "other"), "indexed"));
    ASSERT(has(index(a, "shared"), "indexed"));
    /* A worktree of A, there and back; the repository's ADR stays. */
    ASSERT(has(index(wt, "shared"), "indexed"));
    ASSERT(has(mcp_tool_text(srv, "manage_adr", shared + ",\"mode\":\"get\"}"), "ADR-OF-A"));
    /* The recorded worktree may be gone by the time the next one takes over. */
    ASSERT_EQ(system(("git -C \"" + a + "\" worktree remove --force \"" + wt + "\"").c_str()), 0);
    ASSERT(has(index(b, "shared"), "already indexes"));
    ASSERT(has(index(a, "shared"), "indexed"));
    ASSERT(has(mcp_tool_text(srv, "manage_adr", shared + ",\"mode\":\"get\"}"), "ADR-OF-A"));

    /* A damaged database has no owner to protect: re-indexing repairs it. */
    ASSERT_EQ(th_write_file((cache + "/broken.db").c_str(), "not a database"), 0);
    ASSERT(has(index(b, "broken"), "indexed"));
    cbm_mcp_server_free(srv);
    th_rmtree(base.c_str());
    PASS();
}

/* Two directories whose paths derive one project name (x-y, x/y). The second
 * used to replace the first one's graph and drop its ADR; it is indexed under
 * a name of its own, and every lookup by path answers for its directory. The
 * plain name stays with the first, also when its directory is gone. */
static int name_collision_case(const char *first_rel, const char *second_rel) {
    char *made = th_mktempdir("cbm_name_fold");
    ASSERT_NOT_NULL(made);
    std::string base = made;
    std::string cache = base + "/cache";
    ASSERT_EQ(th_mkdir_p(cache.c_str()), 0);
    deletion_cache_env env(cache.c_str());
    std::string first = base + "/" + first_rel;
    std::string second = base + "/" + second_rel;
    ASSERT_EQ(th_write_file((first + "/m.py").c_str(), "def from_first():\n    return 1\n"), 0);
    ASSERT_EQ(th_write_file((second + "/m.py").c_str(), "def from_second():\n    return 1\n"), 0);

    auto derive = [](char *(*fn)(const char *), const std::string &root) {
        char *raw = fn(root.c_str());
        std::string name = raw ? raw : "";
        free(raw);
        return name;
    };
    const std::string plain = derive(cbm_project_name_from_path, first);
    ASSERT(derive(cbm_project_name_from_path, second) == plain);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    auto index = [srv](const std::string &root) {
        return mcp_tool_text(srv, "index_repository", "{\"repo_path\":\"" + root + "\"}");
    };
    auto has = [](const std::string &text, const std::string &what) {
        return text.find(what) != std::string::npos;
    };
    auto finds = [srv, has](const std::string &project, const char *fn) {
        return has(mcp_tool_text(srv, "search_graph",
                                 "{\"project\":\"" + project + "\",\"name_pattern\":\"" + fn +
                                     "\"}"),
                   std::string(".m.") + fn);
    };
    auto adr = [srv](const std::string &project) {
        return mcp_tool_text(srv, "manage_adr",
                             "{\"project\":\"" + project + "\",\"mode\":\"get\"}");
    };
    ASSERT(has(index(first), "indexed"));
    ASSERT(derive(cbm_project_name_for_root, first) == plain);
    ASSERT(!has(mcp_tool_text(srv, "manage_adr",
                              "{\"project\":\"" + plain +
                                  "\",\"mode\":\"update\",\"content\":\"ADR-FIRST\"}"),
                "\"isError\":true"));

    std::string out = index(second);
    ASSERT(has(out, "indexed"));
    ASSERT(has(out, "project_note"));
    const std::string keyed = derive(cbm_project_name_for_root, second);
    ASSERT_EQ(keyed.size(), plain.size() + 9);
    ASSERT_EQ(keyed.compare(0, plain.size() + 1, plain + "-"), 0);
    ASSERT(has(out, keyed));

    /* Both graphs, by name and by path; the ADR stays with its owner. */
    ASSERT(finds(plain, "from_first"));
    ASSERT(!finds(plain, "from_second"));
    ASSERT(finds(first, "from_first"));
    ASSERT(finds(keyed, "from_second"));
    ASSERT(finds(second, "from_second"));
    ASSERT(!finds(second, "from_first"));
    ASSERT(has(adr(plain), "ADR-FIRST"));
    ASSERT(!has(adr(second), "ADR-FIRST"));

    /* Again, in both orders: each run finds its own database. */
    ASSERT(!has(index(second), "project_note"));
    ASSERT(!has(index(first), "project_note"));
    ASSERT(finds(plain, "from_first"));
    ASSERT(finds(keyed, "from_second"));
    ASSERT(has(adr(plain), "ADR-FIRST"));

    /* The owner's directory is gone: its index and its ADR are not up for
     * grabs (a volume that is not mounted looks the same). */
    ASSERT_EQ(th_rmtree(first.c_str()), 0);
    ASSERT(has(index(second), "indexed"));
    ASSERT(derive(cbm_project_name_for_root, second) == keyed);
    ASSERT(finds(plain, "from_first"));
    ASSERT(has(adr(plain), "ADR-FIRST"));

    /* Deleted: the plain name is free, the second keeps the one it has. */
    ASSERT(has(mcp_tool_text(srv, "delete_project", "{\"project\":\"" + plain + "\"}"),
               "deleted"));
    ASSERT(has(index(second), keyed));
    ASSERT(finds(second, "from_second"));
    ASSERT(!cbm_file_exists((cache + "/" + plain + ".db").c_str()));
    /* Deleted by path: its own database goes, and it starts over. */
    ASSERT(has(mcp_tool_text(srv, "delete_project", "{\"project\":\"" + second + "\"}"),
               "deleted"));
    ASSERT(!cbm_file_exists((cache + "/" + keyed + ".db").c_str()));
    ASSERT(derive(cbm_project_name_for_root, second) == plain);
    cbm_mcp_server_free(srv);
    th_rmtree(base.c_str());
    PASS();
}

TEST(mcp_index_derived_name_collision_keeps_both_projects) {
    return name_collision_case("x-y", "x/y");
}

TEST(mcp_index_derived_name_collision_reverse_order) {
    return name_collision_case("x/y", "x-y");
}

/* The owner of a derived name that never had a directory here, and a first
 * run for the second one: the stale index survives it. */
TEST(mcp_index_derived_name_of_missing_owner_is_kept) {
    char *made = th_mktempdir("cbm_name_stale");
    ASSERT_NOT_NULL(made);
    std::string base = made;
    std::string cache = base + "/cache";
    ASSERT_EQ(th_mkdir_p(cache.c_str()), 0);
    deletion_cache_env env(cache.c_str());
    std::string b = base + "/p/q";
    ASSERT_EQ(th_write_file((b + "/m.py").c_str(), "def from_b():\n    return 1\n"), 0);
    char *plain = cbm_project_name_from_path(b.c_str());
    ASSERT_NOT_NULL(plain);
    std::string db = cache + "/" + plain + ".db";
    cbm_store_t *s = cbm_store_open_path(db.c_str());
    ASSERT_NOT_NULL(s);
    ASSERT_EQ(cbm_store_upsert_project(s, plain, (base + "/p-q").c_str()), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_adr_store(s, plain, "ADR-STALE"), CBM_STORE_OK);
    cbm_store_close(s);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    std::string out = mcp_tool_text(srv, "index_repository", "{\"repo_path\":\"" + b + "\"}");
    ASSERT(out.find("project_note") != std::string::npos);
    ASSERT(mcp_tool_text(srv, "manage_adr",
                         "{\"project\":\"" + std::string(plain) + "\",\"mode\":\"get\"}")
               .find("ADR-STALE") != std::string::npos);
    char *own = cbm_project_name_for_root(b.c_str());
    ASSERT_NOT_NULL(own);
    ASSERT(strcmp(own, plain) != 0);
    free(own);
    free(plain);
    cbm_mcp_server_free(srv);
    th_rmtree(base.c_str());
    PASS();
}

/* CBM_ALLOWED_ROOT with a non-ASCII directory: read through cbm_safe_getenv,
 * as the narrow environment of Windows mangles it. */
TEST(mcp_index_repository_honors_non_ascii_allowed_root) {
    char *made = th_mktempdir("cbm_allowed_root");
    ASSERT_NOT_NULL(made);
    std::string base = made;
    std::string cache = base + "/cache";
    ASSERT_EQ(th_mkdir_p(cache.c_str()), 0);
    deletion_cache_env env(cache.c_str());
    std::string allowed = base + "/caf\xc3\xa9";
    ASSERT_EQ(th_write_file((allowed + "/in/m.py").c_str(), "def a():\n    return 1\n"), 0);
    ASSERT_EQ(th_write_file((base + "/out/m.py").c_str(), "def a():\n    return 1\n"), 0);
    ASSERT_EQ(cbm_setenv("CBM_ALLOWED_ROOT", allowed.c_str(), 1), 0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    std::string in =
        mcp_tool_text(srv, "index_repository", "{\"repo_path\":\"" + allowed + "/in\"}");
    std::string out =
        mcp_tool_text(srv, "index_repository", "{\"repo_path\":\"" + base + "/out\"}");
    cbm_mcp_server_free(srv);
    cbm_unsetenv("CBM_ALLOWED_ROOT");
    th_rmtree(base.c_str());
    ASSERT(in.find("outside the allowed root") == std::string::npos);
    ASSERT(in.find("indexed") != std::string::npos);
    ASSERT(out.find("outside the allowed root") != std::string::npos);
    PASS();
}

/* A database another process holds locked is reported as busy, not as "not
 * indexed", and is never read around the lock. */
TEST(mcp_locked_database_is_an_incomplete_lookup) {
    char *made = th_mktempdir("cbm_locked_db");
    ASSERT_NOT_NULL(made);
    std::string base = made;
    std::string cache = base + "/cache";
    ASSERT_EQ(th_mkdir_p(cache.c_str()), 0);
    deletion_cache_env env(cache.c_str());
    std::string db = cache + "/locked.db";
    cbm_store_t *s = cbm_store_open_path(db.c_str());
    ASSERT_NOT_NULL(s);
    ASSERT_EQ(cbm_store_upsert_project(s, "locked", base.c_str()), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_exec(s, "PRAGMA journal_mode=DELETE;"), CBM_STORE_OK);
    cbm_store_close(s);
    sqlite3 *writer = NULL;
    ASSERT_EQ(sqlite3_open(db.c_str(), &writer), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(writer, "BEGIN EXCLUSIVE;", NULL, NULL, NULL), SQLITE_OK);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    std::string during = mcp_tool_text(srv, "index_status", "{\"project\":\"locked\"}");
    ASSERT_EQ(sqlite3_exec(writer, "ROLLBACK;", NULL, NULL, NULL), SQLITE_OK);
    sqlite3_close(writer);
    std::string after = mcp_tool_text(srv, "index_status", "{\"project\":\"locked\"}");
    cbm_mcp_server_free(srv);
    th_rmtree(base.c_str());
    ASSERT(during.find("lookup incomplete") != std::string::npos);
    ASSERT(after.find("lookup incomplete") == std::string::npos);
    PASS();
}

TEST(mcp_corrupt_quarantine_busy_preserves_generation) {
    char root[256] = "/tmp/cbm_repair_lease_XXXXXX";
    ASSERT(cbm_mkdtemp(root));
    deletion_cache_env env(root);
    std::string db = std::string(root) + "/damaged.db";
    sqlite3 *raw = NULL;
    ASSERT_EQ(sqlite3_open(db.c_str(), &raw), SQLITE_OK);
    // Valid SQLite bytes with a confirmed invalid project root (not a transient schema error).
    ASSERT_EQ(sqlite3_exec(raw, "CREATE TABLE projects(root_path TEXT); INSERT INTO projects VALUES('1invalid');", NULL, NULL, NULL), SQLITE_OK);
    sqlite3_close(raw);
    ASSERT_EQ(th_write_file((db + "-wal").c_str(), "keep wal"), 0);
    ASSERT_EQ(th_write_file((db + "-shm").c_str(), "keep shm"), 0);
    ASSERT_EQ(th_write_file((db + ".corrupt").c_str(), "old backup"), 0);
    std::string before = deletion_file_bytes(db);
    cbm_db_lease_t *lease = NULL;
    ASSERT_EQ(cbm_db_lease_try_acquire(db.c_str(), &lease), 0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_mcp_server_set_scan_fallback(srv, false);
    char *result = cbm_mcp_handle_tool(srv, "index_status", "{\"project\":\"damaged\"}");
    ASSERT(result && strstr(result, "lookup incomplete"));
    free(result);
    ASSERT(deletion_file_bytes(db) == before);
    ASSERT(deletion_file_bytes(db + "-wal") == "keep wal");
    // A normal READONLY SQLite connection rebuilds this deliberately invalid
    // shared-memory index. Repair must not unlink it; its bytes are not durable.
    ASSERT(cbm_is_regular_file((db + "-shm").c_str()));
    ASSERT(deletion_file_bytes(db + ".corrupt") == "old backup");
    cbm_db_lease_release(lease);
    // Once admitted, the normal confirmed-corruption recovery still runs.
    result = cbm_mcp_handle_tool(srv, "index_status", "{\"project\":\"damaged\"}");
    ASSERT(result && strstr(result, "integrity check"));
    free(result);
    ASSERT(!cbm_is_regular_file(db.c_str()));
    ASSERT(deletion_file_bytes(db + ".corrupt") == before);
    ASSERT(cbm_is_regular_file((db + ".index.lock").c_str()));
    cbm_mcp_server_free(srv);
    th_rmtree(root);
    PASS();
}

#ifndef _WIN32
#include <cli/cli.h>
struct symlink_prune_grace {
    char *old = getenv("CBM_WATCHER_PRUNE_GRACE_S") ? strdup(getenv("CBM_WATCHER_PRUNE_GRACE_S")) : NULL;
    symlink_prune_grace() { cbm_setenv("CBM_WATCHER_PRUNE_GRACE_S", "0", 1); }
    ~symlink_prune_grace() {
        if (old) { cbm_setenv("CBM_WATCHER_PRUNE_GRACE_S", old, 1); free(old); }
        else { cbm_unsetenv("CBM_WATCHER_PRUNE_GRACE_S"); }
    }
};
TEST(mcp_destructive_symlink_paths_preserve_backing_database) {
    char root[256] = "/tmp/cbm_delete_alias_XXXXXX";
    ASSERT(cbm_mkdtemp(root));
    std::string cache = std::string(root) + "/cache";
    ASSERT(cbm_mkdir_p(cache.c_str(), 0755));
    deletion_cache_env env(cache.c_str());
    symlink_prune_grace grace;
    std::string backing = std::string(root) + "/backing.db";
    std::string alias = cache + "/alias.db";
    sqlite3 *raw = NULL;
    ASSERT_EQ(sqlite3_open(backing.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "CREATE TABLE projects(root_path TEXT); INSERT INTO projects VALUES('1invalid');", NULL, NULL, NULL), SQLITE_OK);
    sqlite3_close(raw);
    std::string original = deletion_file_bytes(backing);
    ASSERT_EQ(th_write_file((backing + "-wal").c_str(), "backing wal"), 0);
    ASSERT_EQ(th_write_file((backing + "-shm").c_str(), "backing shm"), 0);
    for (int operation = 0; operation < 4; ++operation) {
        ASSERT_EQ(symlink(backing.c_str(), alias.c_str()), 0);
        ASSERT_EQ(th_write_file((alias + "-wal").c_str(), "alias wal"), 0);
        ASSERT_EQ(th_write_file((alias + "-shm").c_str(), "alias shm"), 0);
        if (operation == 0 || operation == 1) {
            cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
            cbm_mcp_server_set_scan_fallback(srv, false);
            if (operation == 0) {
                cbm_db_lease_t *lease = NULL;
                ASSERT_EQ(cbm_db_lease_try_acquire(backing.c_str(), &lease), 0);
                char *busy = cbm_mcp_handle_tool(srv, "delete_project", "{\"project\":\"alias\"}");
                ASSERT(cbm_mcp_result_is_index_busy(busy));
                free(busy);
                ASSERT(deletion_file_bytes(alias) == original);
                ASSERT(deletion_file_bytes(alias + "-wal") == "alias wal");
                cbm_db_lease_release(lease);
            }
            char *result = cbm_mcp_handle_tool(srv, operation == 0 ? "delete_project" : "index_status", "{\"project\":\"alias\"}");
            ASSERT(result && strstr(result, operation == 0 ? "deleted" : "integrity check"));
            free(result);
            cbm_mcp_server_free(srv);
        } else if (operation == 2) {
            // Earlier MCP operations also created _config.db in this cache.
            // It is the user's settings store, not a project index, so CLI
            // cleanup removes only the alias database (upstream 46015320).
            ASSERT_EQ(cbm_remove_indexes(root), 1);
        } else {
            cbm_watcher_t *w = cbm_watcher_new(NULL, NULL, NULL);
            std::string missing = std::string(root) + "/missing-root";
            cbm_watcher_watch(w, "alias", missing.c_str());
            for (int i = 0; i < 3; ++i) { cbm_watcher_poll_once(w); }
            ASSERT_EQ(cbm_watcher_watch_count(w), 0);
            cbm_watcher_free(w);
        }
        struct stat st;
        ASSERT(lstat(alias.c_str(), &st) != 0); // Remove requested entry, not referent.
        ASSERT(deletion_file_bytes(backing) == original);
        ASSERT(deletion_file_bytes(backing + "-wal") == "backing wal");
        // The read-only corruption check may rebuild SQLite's shared-memory
        // index through the alias. It must not delete the backing sidecar.
        ASSERT(cbm_is_regular_file((backing + "-shm").c_str()));
        ASSERT(!cbm_is_regular_file((alias + "-wal").c_str()));
        ASSERT(!cbm_is_regular_file((alias + "-shm").c_str()));
        ASSERT(cbm_is_regular_file((backing + ".index.lock").c_str()));
    }
    struct stat backup;
    ASSERT_EQ(lstat((alias + ".corrupt").c_str(), &backup), 0);
    ASSERT(S_ISLNK(backup.st_mode)); // Quarantine renamed the alias itself.
    th_rmtree(root);
    PASS();
}
#endif

/* ══════════════════════════════════════════════════════════════════
 *  #713 — the auto_index_limit admission guard
 *
 *  The old guard counted `git ls-files | wc -l`, which is 0 outside a
 *  checkout, so a plain directory of 60k files was admitted and walked in
 *  full (tens of GB RSS). The bounded discovery count applies to every root.
 * ══════════════════════════════════════════════════════════════════ */

static char *autoindex_limit_fixture(int files, bool git_root) {
    char *base = th_mktempdir("cbm_autoindex_limit");
    if (!base) {
        return NULL;
    }
    for (int i = 0; i < files; i++) {
        char rel[64];
        char body[96];
        snprintf(rel, sizeof(rel), "f%d.py", i);
        snprintf(body, sizeof(body), "def f%d():\n    return %d\n", i, i);
        th_write_file(TH_PATH(base, rel), body);
    }
    if (git_root) {
        th_write_file(TH_PATH(base, ".git/HEAD"), "ref: refs/heads/main\n");
    }
    return base;
}

/* The reporter's shape scaled down (60 files vs limit 50): a PLAIN directory
 * over the limit is refused. RED on the `git ls-files` guard (count 0). */
TEST(autoindex_limit_guards_non_git_root_issue713) {
    char *base = autoindex_limit_fixture(60, false);
    ASSERT_NOT_NULL(base);
    int count = -1;
    bool admitted = cbm_mcp_auto_index_within_file_limit(base, 50, &count);
    th_cleanup(base);
    ASSERT_FALSE(admitted);
    ASSERT_EQ(count, 51);
    PASS();
}

/* One file under the limit is admitted with the exact count — the guard bounds,
 * it does not fail closed on every non-git root. A checkout is judged the same. */
TEST(autoindex_limit_admits_under_limit_issue713) {
    char *plain = autoindex_limit_fixture(49, false);
    ASSERT_NOT_NULL(plain);
    int count = -1;
    bool admitted = cbm_mcp_auto_index_within_file_limit(plain, 50, &count);
    th_cleanup(plain);
    ASSERT_TRUE(admitted);
    ASSERT_EQ(count, 49);

    char *checkout = autoindex_limit_fixture(60, true);
    ASSERT_NOT_NULL(checkout);
    count = -1;
    admitted = cbm_mcp_auto_index_within_file_limit(checkout, 50, &count);
    th_cleanup(checkout);
    ASSERT_FALSE(admitted);
    ASSERT_EQ(count, 51);

    count = 5;
    ASSERT_FALSE(
        cbm_mcp_auto_index_within_file_limit("/nonexistent/cbm-autoindex-713", 50, &count));
    ASSERT_EQ(count, -1);
    PASS();
}

/* CBM_INDEX_MAX_RESTARTS: 0 means no restarts (the old reader kept 100), and an
 * unreadable value keeps the default instead of silently becoming 0. */
TEST(index_restart_cap_reads_env_strictly) {
    char *old = getenv("CBM_INDEX_MAX_RESTARTS") ? strdup(getenv("CBM_INDEX_MAX_RESTARTS")) : NULL;
    cbm_unsetenv("CBM_INDEX_MAX_RESTARTS");
    int unset_cap = cbm_index_restart_cap_for_testing();
    cbm_setenv("CBM_INDEX_MAX_RESTARTS", "0", 1);
    int zero_cap = cbm_index_restart_cap_for_testing();
    cbm_setenv("CBM_INDEX_MAX_RESTARTS", "abc", 1);
    int bad_cap = cbm_index_restart_cap_for_testing();
    cbm_setenv("CBM_INDEX_MAX_RESTARTS", "7", 1);
    int seven_cap = cbm_index_restart_cap_for_testing();
    cbm_setenv("CBM_INDEX_MAX_RESTARTS", "-3", 1);
    int negative_cap = cbm_index_restart_cap_for_testing();
    if (old) {
        cbm_setenv("CBM_INDEX_MAX_RESTARTS", old, 1);
        free(old);
    } else {
        cbm_unsetenv("CBM_INDEX_MAX_RESTARTS");
    }
    ASSERT_EQ(unset_cap, 100);
    ASSERT_EQ(zero_cap, 0);
    ASSERT_EQ(bad_cap, 100);
    ASSERT_EQ(seven_cap, 7);
    ASSERT_EQ(negative_cap, 100);
    PASS();
}

/* ── BM25 prose search (#518 / #519) ───────────────────────────────
 *
 * Section and Module used to be filtered out of BM25 results outright, which
 * made the prose they carry unreachable however it was indexed. These cover the
 * query side: prose is findable, the labels come back, ranked and count queries
 * agree, and identifiers still outrank prose. */

static cbm_node_t prose_node(const char *proj, const char *label, const char *name, const char *qn,
                             const char *file, const char *props) {
    cbm_node_t n = {};
    n.project = proj;
    n.label = label;
    n.name = name;
    n.qualified_name = qn;
    n.file_path = file;
    n.start_line = 1;
    n.end_line = 9;
    n.properties_json = props;
    return n;
}

static cbm_mcp_server_t *setup_prose_search_server(const char *proj) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/prose");
    cbm_node_t section =
        prose_node(proj, "Section", "Installation", "prose.README.Installation", "README.md",
                   "{\"docstring\":\"provisions an ephemeral workstation runner and seeds the "
                   "cache\"}");
    cbm_store_upsert_node(st, &section);
    cbm_node_t module = prose_node(proj, "Module", "action.yml", "prose.action_yml", "action.yml",
                                   "{\"docstring\":\"aggregates telemetry from every shard\"}");
    cbm_store_upsert_node(st, &module);
    cbm_node_t fn = prose_node(proj, "Function", "telemetryCollector",
                               "prose.src.telemetryCollector", "src/collect.c", NULL);
    cbm_store_upsert_node(st, &fn);
    cbm_store_fts_rebuild(st);
    return srv;
}

static char *prose_search(cbm_mcp_server_t *srv, const char *proj, const char *query) {
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":518,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"%s\",\"query\":\"%s\",\"limit\":10}}}",
             proj, query);
    char *resp = cbm_mcp_server_handle(srv, req);
    if (!resp) {
        return NULL;
    }
    char *inner = extract_text_content(resp);
    free(resp);
    return inner;
}

TEST(bm25_finds_section_by_its_prose_issue518) {
    cbm_mcp_server_t *srv = setup_prose_search_server("prose518");
    ASSERT_NOT_NULL(srv);
    /* "ephemeral" appears in NO identifier — only in the section's body. */
    char *inner = prose_search(srv, "prose518", "ephemeral");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
    ASSERT_NOT_NULL(strstr(inner, "prose.README.Installation"));
    ASSERT_NOT_NULL(strstr(inner, "Section"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_finds_module_by_promoted_description_issue519) {
    cbm_mcp_server_t *srv = setup_prose_search_server("prose519");
    ASSERT_NOT_NULL(srv);
    char *inner = prose_search(srv, "prose519", "shard");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "prose.action_yml"));
    ASSERT_NOT_NULL(strstr(inner, "Module"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_results_and_total_stay_consistent_issue518) {
    /* Ranked and count queries share an inner window and MIRROR each other's
     * filter; changing the exclusions (or weights) in one alone desyncs them. */
    cbm_mcp_server_t *srv = setup_prose_search_server("prosecount");
    ASSERT_NOT_NULL(srv);
    char *inner = prose_search(srv, "prosecount", "telemetry");
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    int total = (int)yyjson_get_int(yyjson_obj_get(root, "total"));
    int results = (int)yyjson_arr_size(yyjson_obj_get(root, "results"));
    yyjson_doc_free(doc);
    /* The Module (body) and the Function (name) both match and are eligible. */
    ASSERT_EQ(total, 2);
    ASSERT_EQ(results, total);
    ASSERT_NOT_NULL(strstr(inner, "prose.action_yml"));
    ASSERT_NOT_NULL(strstr(inner, "prose.src.telemetryCollector"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}
/* Shared fixture for the two BM25 findability probes (upstream, measured on
 * JetBrains/Exposed and django/django): a Class named exactly like the query,
 * that class's own Methods, and test Methods whose long names repeat the
 * query token — the shapes that outranked the class and hid it entirely. */
static cbm_mcp_server_t *setup_bm25_findability_server(const char *proj) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/bm25-findability");
    struct {
        const char *label, *name, *qn, *file;
    } rows[] = {
        {"Class", "Table", "bf.core.Table.Table", "core/Table.kt"},
        {"Method", "unquoted", "bf.core.Table.Table.unquoted", "core/Table.kt"},
        {"Method", "describe", "bf.core.Table.Table.describe", "core/Table.kt"},
        {"Method", "table references table with same name in other database",
         "bf.tests.SchemaTests.table_references_table_with_same_name", "tests/Schema.kt"},
        {"Method", "table references table with same name in mysql",
         "bf.tests.SchemaTests.table_references_table_with_same_name_mysql", "tests/Schema.kt"},
        {"Function", "get_object_or_404", "bf.shortcuts.get_object_or_404", "shortcuts.py"},
        {"Method", "test_get_object_or_404", "bf.tests.GetObjectOr404Tests.test_get_object_or_404",
         "tests/tests.py"},
        {"Method", "test_get_object_or_404_queryset_attribute_error",
         "bf.tests.GetObjectOr404Tests.test_get_object_or_404_queryset_attribute_error",
         "tests/tests.py"},
        {"Method", "test_get_object_or_404_bad_class",
         "bf.tests.GetListObjectOr404Test.test_get_object_or_404_bad_class", "tests/async.py"},
    };
    for (auto &row : rows) {
        cbm_node_t n = prose_node(proj, row.label, row.name, row.qn, row.file, NULL);
        cbm_store_upsert_node(st, &n);
    }
    cbm_store_fts_rebuild(st);
    return srv;
}

static char *bm25_find_search(cbm_mcp_server_t *srv, const char *proj, const char *query,
                              const char *label) {
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":554,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"%s\",\"query\":\"%s\"%s%s%s,\"limit\":5}}}",
             proj, query, label ? ",\"label\":\"" : "", label ? label : "", label ? "\"" : "");
    char *resp = cbm_mcp_server_handle(srv, req);
    if (!resp) {
        return NULL;
    }
    char *inner = extract_text_content(resp);
    free(resp);
    return inner;
}

/* First result's qualified_name, or "" (static buffer). */
static const char *bm25_first_qn(const char *inner) {
    static char qn[256];
    qn[0] = '\0';
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    if (!doc) {
        return qn;
    }
    yyjson_val *results = yyjson_obj_get(yyjson_doc_get_root(doc), "results");
    yyjson_val *first = results ? yyjson_arr_get_first(results) : NULL;
    const char *s = first ? yyjson_get_str(yyjson_obj_get(first, "qualified_name")) : NULL;
    snprintf(qn, sizeof(qn), "%s", s ? s : "");
    yyjson_doc_free(doc);
    return qn;
}

/* Upstream 397f3f0f: an empty semantic_query array is ignored. The answer
 * with `"semantic_query":[]` is byte-identical to the answer without it, for
 * BM25, structural and unfiltered requests alike. */
TEST(tool_search_graph_empty_semantic_query_is_ignored) {
    cbm_mcp_server_t *srv = setup_bm25_findability_server("bf-empty-sq");
    ASSERT_NOT_NULL(srv);
    const char *cases[] = {
        "\"query\":\"Table\",\"label\":\"Class\",",
        "\"query\":\"Table\",",
        "\"query\":\"\",",
        "\"name_pattern\":\"^Table$\",",
        "",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char args[512];
        snprintf(args, sizeof(args), "{\"project\":\"bf-empty-sq\",%s\"limit\":5}", cases[i]);
        char *baseline = cbm_mcp_handle_tool(srv, "search_graph", args);
        ASSERT_NOT_NULL(baseline);
        ASSERT_NULL(strstr(baseline, "\"isError\":true"));
        ASSERT_NOT_NULL(strstr(baseline, "Table"));

        snprintf(args, sizeof(args),
                 "{\"project\":\"bf-empty-sq\",%s\"semantic_query\":[],\"limit\":5}", cases[i]);
        char *response = cbm_mcp_handle_tool(srv, "search_graph", args);
        ASSERT_NOT_NULL(response);
        ASSERT_NULL(strstr(response, "\"isError\":true"));
        ASSERT_STR_EQ(response, baseline);
        free(response);
        free(baseline);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

/* A table row holding the unit vector of one axis: rows on the same axis have
 * cosine 1, rows on different axes 0. */
static bool sem_insert_axis(cbm_store_t *st, const char *sql, const char *token, int64_t node_id,
                            int axis) {
    signed char vec[768] = {0};
    vec[axis] = 127;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(cbm_store_get_db(st), sql, -1, &stmt, NULL) != SQLITE_OK) {
        return false;
    }
    if (token) {
        sqlite3_bind_text(stmt, 1, token, -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_int64(stmt, 1, node_id);
    }
    sqlite3_bind_blob(stmt, 2, vec, sizeof(vec), SQLITE_TRANSIENT);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

/* Vectors and words for one small project. `reverse` writes the nodes in the
 * opposite order, as another index run may. */
static cbm_mcp_server_t *setup_semantic_server(bool reverse) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, "sem");
    cbm_store_upsert_project(st, "sem", "/tmp/sem");
    if (cbm_store_exec(st, "CREATE TABLE node_vectors (node_id INTEGER PRIMARY KEY,"
                           " project TEXT NOT NULL, vector BLOB NOT NULL);"
                           "CREATE TABLE token_vectors (id INTEGER PRIMARY KEY,"
                           " project TEXT NOT NULL, token TEXT NOT NULL, vector BLOB NOT NULL,"
                           " idf INTEGER NOT NULL);") != CBM_STORE_OK) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    const struct {
        const char *name, *qn, *file;
        int axis;
    } rows[] = {
        {"camera", "sem.a.camera", "a.py", 1},
        {"url_for", "sem.a.url_for", "a.py", 2},
        {"GraphBuffer", "sem.g.GraphBuffer", "g.py", 3},
        {"tie_a", "sem.t.tie_a", "t.py", 5},
        {"tie_b", "sem.t.tie_b", "t.py", 5},
        {"tie_c", "sem.t.tie_c", "t.py", 5},
        {"shutter", "sem.tests.shutter", "tests/s.py", 6},
        {"close_blades", "sem.z.close_blades", "z.py", 6},
    };
    const int n = (int)(sizeof(rows) / sizeof(rows[0]));
    bool ok = true;
    for (int i = 0; i < n; i++) {
        const auto &row = rows[reverse ? n - 1 - i : i];
        cbm_node_t node = prose_node("sem", "Function", row.name, row.qn, row.file, NULL);
        int64_t id = cbm_store_upsert_node(st, &node);
        ok = ok && sem_insert_axis(st, "INSERT INTO node_vectors VALUES (?1, 'sem', ?2);", NULL, id,
                                   row.axis);
    }
    const struct {
        const char *token;
        int axis;
    } tokens[] = {{"camera", 1}, {"url", 2},  {"for", 2},     {"graph", 3},
                  {"buffer", 3}, {"the", 4},  {"twins", 5},   {"shutter", 6},
                  {"test", 7}};
    for (const auto &token : tokens) {
        ok = ok && sem_insert_axis(st,
                                   "INSERT INTO token_vectors (project, token, vector, idf)"
                                   " VALUES ('sem', ?1, ?2, 2000);",
                                   token.token, 0, token.axis);
    }
    cbm_store_fts_rebuild(st);
    if (!ok) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    return srv;
}

/* "name name ..." of semantic_results in order, then "|hint" when there is one;
 * "error" for an isError answer. */
static std::string semantic_answer(cbm_mcp_server_t *srv, const char *keywords, int limit) {
    char args[1024];
    snprintf(args, sizeof(args), "{\"project\":\"sem\",\"semantic_query\":%s,\"limit\":%d}",
             keywords, limit);
    char *resp = cbm_mcp_handle_tool(srv, "search_graph", args);
    std::string out = "no answer";
    yyjson_doc *doc = resp ? yyjson_read(resp, strlen(resp), 0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *text = yyjson_get_str(
        yyjson_obj_get(yyjson_arr_get_first(yyjson_obj_get(root, "content")), "text"));
    yyjson_doc *inner = text ? yyjson_read(text, strlen(text), 0) : NULL;
    if (yyjson_is_true(yyjson_obj_get(root, "isError"))) {
        out = "error";
    } else if (inner) {
        out = "";
        size_t idx = 0;
        size_t max = 0;
        yyjson_val *row = NULL;
        yyjson_val *rows = yyjson_obj_get(yyjson_doc_get_root(inner), "semantic_results");
        yyjson_arr_foreach(rows, idx, max, row) {
            const char *name = yyjson_get_str(yyjson_obj_get(row, "name"));
            out += std::string(idx ? " " : "") + (name ? name : "?");
        }
        const char *hint =
            yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(inner), "semantic_hint"));
        if (hint) {
            out += std::string("|") + hint;
        }
    }
    yyjson_doc_free(inner);
    yyjson_doc_free(doc);
    free(resp);
    return out;
}

static bool semantic_is(cbm_mcp_server_t *srv, const char *keywords, int limit, const char *want) {
    std::string got = semantic_answer(srv, keywords, limit);
    if (got != want) {
        printf("%s: got \"%s\", want \"%s\"\n", keywords, got.c_str(), want);
    }
    return got == want;
}

/* Upstream b4219f02..efceb7e8: keywords were hashed whole, so an identifier, a
 * capital, a phrase or a nonsense word got an arbitrary vector and returned
 * noise at cosine ~0.1. They are split into the index's words now. */
TEST(tool_semantic_query_uses_the_words_of_the_index) {
    cbm_mcp_server_t *srv = setup_semantic_server(false);
    ASSERT_NOT_NULL(srv);
    ASSERT_TRUE(semantic_is(srv, "[\"camera\"]", 1, "camera"));
    ASSERT_TRUE(semantic_is(srv, "[\"Camera\"]", 1, "camera"));
    ASSERT_TRUE(semantic_is(srv, "[\"GraphBuffer\"]", 1, "GraphBuffer"));
    ASSERT_TRUE(semantic_is(srv, "[\"graph_buffer\"]", 1, "GraphBuffer"));
    ASSERT_TRUE(semantic_is(srv, "[\"GRAPH buffer\"]", 1, "GraphBuffer"));
    /* A function word steps back while another word remains, and counts alone. */
    ASSERT_TRUE(semantic_is(srv, "[\"the camera\"]", 1, "camera"));
    ASSERT_TRUE(semantic_is(srv, "[\"for\"]", 1, "url_for"));
    /* No word is known: no rows, and the answer says so. */
    std::string none = semantic_answer(srv, "[\"xqzzyblorp\"]", 5);
    ASSERT_EQ(none[0], '|');
    ASSERT_NOT_NULL(strstr(none.c_str(), "\"xqzzyblorp\""));
    /* One of two is known: it is answered, and the other one is named. */
    std::string half = semantic_answer(srv, "[\"camera\",\"xqzzy\\\"\\nblorp\"]", 1);
    ASSERT_EQ(half.compare(0, 7, "camera|"), 0);
    ASSERT_NOT_NULL(strstr(half.c_str(), "\"xqzzy'?blorp\""));
    /* FTS5 operators and quotes in a keyword are text. */
    ASSERT_TRUE(semantic_is(srv, "[\"camera NEAR(\\\" OR *\"]", 1, "camera"));
    cbm_mcp_server_free(srv);
    PASS();
}

/* Code comes before tests unless a keyword asks for tests, and equal scores
 * follow the qualified name, whatever order the nodes were written in; every
 * top-K is the beginning of every larger one. */
TEST(tool_semantic_query_order_is_stable) {
    cbm_mcp_server_t *forward = setup_semantic_server(false);
    cbm_mcp_server_t *reversed = setup_semantic_server(true);
    ASSERT_NOT_NULL(forward);
    ASSERT_NOT_NULL(reversed);
    ASSERT_TRUE(semantic_is(forward, "[\"twins\"]", 3, "tie_a tie_b tie_c"));
    ASSERT_TRUE(semantic_is(reversed, "[\"twins\"]", 3, "tie_a tie_b tie_c"));
    ASSERT_TRUE(semantic_is(forward, "[\"shutter\"]", 1, "close_blades"));
    ASSERT_TRUE(semantic_is(forward, "[\"shutter\", \"test\"]", 1, "shutter"));
    for (const char *query : {"[\"twins\"]", "[\"shutter\"]", "[\"camera\",\"graph\"]"}) {
        std::string all = semantic_answer(forward, query, 8);
        ASSERT_TRUE(semantic_is(reversed, query, 8, all.c_str()));
        for (int k = 1; k < 8; k++) {
            std::string top = semantic_answer(forward, query, k);
            ASSERT_EQ(all.compare(0, top.size() + 1, top + " "), 0);
        }
        if (strstr(query, "shutter")) { /* the only test comes last */
            ASSERT_STR_EQ(all.c_str() + all.rfind(' '), " shutter");
        }
    }
    cbm_mcp_server_free(forward);
    cbm_mcp_server_free(reversed);
    PASS();
}

/* Many matching tests must not take the places of the one matching function. */
TEST(tool_semantic_query_tests_do_not_crowd_out_code) {
    cbm_mcp_server_t *srv = setup_semantic_server(false);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    for (int i = 0; i < 80; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "sem.tests.frobnicate%d", i);
        cbm_node_t n = prose_node("sem", "Function", "frobnicate", qn, "tests/frobnicate.py", NULL);
        ASSERT_GT(cbm_store_upsert_node(st, &n), 0);
    }
    cbm_node_t n = prose_node("sem", "Function", "run_frobnicate_with_many_options",
                              "sem.core.run_frobnicate", "core.py", NULL);
    ASSERT_GT(cbm_store_upsert_node(st, &n), 0);
    cbm_store_fts_rebuild(st);
    ASSERT_TRUE(semantic_is(srv, "[\"frobnicate\"]", 1, "run_frobnicate_with_many_options"));
    cbm_mcp_server_free(srv);
    PASS();
}

/* No vectors (fast mode) and an unreadable index are not "no matches". */
TEST(tool_semantic_query_says_when_it_cannot_search) {
    cbm_mcp_server_t *srv = setup_semantic_server(false);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_EQ(cbm_store_exec(st, "ALTER TABLE token_vectors RENAME COLUMN idf TO other;"),
              CBM_STORE_OK);
    ASSERT_TRUE(semantic_is(srv, "[\"camera\"]", 1, "error"));
    ASSERT_EQ(cbm_store_exec(st, "DROP TABLE node_vectors;"), CBM_STORE_OK);
    ASSERT_NOT_NULL(strstr(semantic_answer(srv, "[\"camera\"]", 1).c_str(), "has no vectors"));
    cbm_mcp_server_free(srv);
    PASS();
}

/* The label filter must apply in query (BM25) mode exactly as in structural
 * mode: `query=Table label=Class` returns the class, and no Method; the
 * reported total describes the filtered rows. */
TEST(bm25_applies_label_filter) {
    cbm_mcp_server_t *srv = setup_bm25_findability_server("bf-label");
    ASSERT_NOT_NULL(srv);
    char *inner = bm25_find_search(srv, "bf-label", "Table", "Class");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
    ASSERT_NOT_NULL(strstr(inner, "bf.core.Table.Table"));
    ASSERT_NULL(strstr(inner, "\"Method\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* The definition whose NAME is the query ranks first: the `Table` class above
 * its own methods and above test methods that repeat "table" three times; the
 * `get_object_or_404` function above the test methods that contain it. */
TEST(bm25_ranks_exact_name_first) {
    cbm_mcp_server_t *srv = setup_bm25_findability_server("bf-exact");
    ASSERT_NOT_NULL(srv);
    char *inner = bm25_find_search(srv, "bf-exact", "Table", NULL);
    ASSERT_NOT_NULL(inner);
    ASSERT_STR_EQ(bm25_first_qn(inner), "bf.core.Table.Table");
    free(inner);
    inner = bm25_find_search(srv, "bf-exact", "get_object_or_404", NULL);
    ASSERT_NOT_NULL(inner);
    ASSERT_STR_EQ(bm25_first_qn(inner), "bf.shortcuts.get_object_or_404");
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* The FTS window stops at BM25_INNER_LIMIT (2000) hits for speed, and the
 * label filter and exact-name tier used to run only on what survived it. With
 * 2200 Methods named `Target` and one `Target` Class whose long path ranks it
 * last in BM25, `query=Target label=Class` answered total 0. Rows named
 * exactly the query now join the candidates whatever their BM25 position. */
TEST(bm25_exact_name_survives_the_inner_limit) {
    const char *proj = "bf-inner";
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/bm25-inner");
    ASSERT_EQ(cbm_store_begin(st), CBM_STORE_OK);
    for (int i = 0; i < 2200; i++) {
        char qn[64];
        char file[32];
        snprintf(qn, sizeof(qn), "bf.m%d.Target", i);
        snprintf(file, sizeof(file), "m%d.kt", i);
        cbm_node_t n = prose_node(proj, "Method", "Target", qn, file, NULL);
        cbm_store_upsert_node(st, &n);
    }
    cbm_node_t cls = prose_node(proj, "Class", "Target",
                                "bf.very.deeply.nested.package.path.with.many.more.segments."
                                "than.any.method.has.Target",
                                "very/deeply/nested/package/path/with/many/more/segments/"
                                "than/any/method/has/Target.kt",
                                NULL);
    cbm_store_upsert_node(st, &cls);
    ASSERT_EQ(cbm_store_commit(st), CBM_STORE_OK);
    cbm_store_fts_rebuild(st);

    char *inner = bm25_find_search(srv, proj, "Target", "Class");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1"));
    ASSERT_NOT_NULL(strstr(inner, "than.any.method.has.Target"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* The label filter must see past the FTS window for PARTIAL matches too:
 * 2100 Methods matching `needle` fill the 2000-row window, and a Class that
 * only matches through its path used to vanish — `query=needle label=Class`
 * answered total 0 while structural search found the class. */
TEST(bm25_label_filter_survives_the_inner_limit) {
    const char *proj = "bf-label-inner";
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/bm25-label-inner");
    ASSERT_EQ(cbm_store_begin(st), CBM_STORE_OK);
    for (int i = 0; i < 2100; i++) {
        char name[48];
        char qn[80];
        char file[32];
        snprintf(name, sizeof(name), "needle_%d", i);
        snprintf(qn, sizeof(qn), "bf.m%d.needle_%d", i, i);
        snprintf(file, sizeof(file), "m%d.kt", i);
        cbm_node_t n = prose_node(proj, "Method", name, qn, file, NULL);
        cbm_store_upsert_node(st, &n);
    }
    cbm_node_t cls = prose_node(proj, "Class", "Holder",
                                "bf.very.deeply.nested.package.path.with.many.segments.Holder",
                                "very/deeply/nested/package/path/with/many/segments/needle/"
                                "Holder.kt",
                                NULL);
    cbm_store_upsert_node(st, &cls);
    ASSERT_EQ(cbm_store_commit(st), CBM_STORE_OK);
    cbm_store_fts_rebuild(st);

    char *inner = bm25_find_search(srv, proj, "needle", "Class");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1"));
    ASSERT_NOT_NULL(strstr(inner, "many.segments.Holder"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* 2100 Methods named `needle_<n>` fill the 2000-row FTS window for
 * `needle`. Used by the two probes below. */
static cbm_mcp_server_t *setup_bm25_saturated_server(const char *proj) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/bm25-saturated");
    cbm_store_begin(st);
    for (int i = 0; i < 2100; i++) {
        char name[48];
        char qn[80];
        char file[32];
        snprintf(name, sizeof(name), "needle_%d", i);
        snprintf(qn, sizeof(qn), "bf.m%d.needle_%d", i, i);
        snprintf(file, sizeof(file), "m%d.kt", i);
        cbm_node_t n = prose_node(proj, "Method", name, qn, file, NULL);
        cbm_store_upsert_node(st, &n);
    }
    cbm_node_t cls = prose_node(proj, "Class", "Needle",
                                "bf.very.deeply.nested.package.path.with.many.segments.Needle",
                                "very/deeply/nested/package/path/with/many/segments/Needle.kt",
                                NULL);
    cbm_store_upsert_node(st, &cls);
    cbm_node_t special =
        prose_node(proj, "Method", "needle_special",
                   "bf.lib.special.very.deeply.nested.package.path.Holder.needle_special",
                   "lib/special/very/deeply/nested/package/path/with/many/segments/Holder.kt",
                   NULL);
    cbm_store_upsert_node(st, &special);
    cbm_store_commit(st);
    cbm_store_fts_rebuild(st);
    return srv;
}

static char *bm25_search_args(cbm_mcp_server_t *srv, const char *args) {
    char req[768];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":555,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":%s}}",
             args);
    char *resp = cbm_mcp_server_handle(srv, req);
    if (!resp) {
        return NULL;
    }
    char *inner = extract_text_content(resp);
    free(resp);
    return inner;
}

/* A definition named like the query up to case (`Needle` for `needle`) gets
 * the ranking's case-insensitive exact tier, so it must be a candidate even
 * when its BM25 score puts it outside the saturated window. */
TEST(bm25_case_insensitive_exact_name_survives_the_inner_limit) {
    cbm_mcp_server_t *srv = setup_bm25_saturated_server("bf-nocase");
    ASSERT_NOT_NULL(srv);
    char *inner = bm25_search_args(srv, "{\"project\":\"bf-nocase\",\"query\":\"needle\","
                                        "\"limit\":5}");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
    ASSERT_STR_EQ(bm25_first_qn(inner), "bf.very.deeply.nested.package.path.with.many.segments.Needle");
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* label AND file_pattern: the window holds 2000 Methods, none under
 * lib/special. Counting label rows alone would call the window full and skip
 * the expansion, and the path filter would then leave total 0. */
TEST(bm25_label_and_path_filter_survive_the_inner_limit) {
    cbm_mcp_server_t *srv = setup_bm25_saturated_server("bf-labelpath");
    ASSERT_NOT_NULL(srv);
    char *inner = bm25_search_args(srv, "{\"project\":\"bf-labelpath\",\"query\":\"needle\","
                                        "\"label\":\"Method\",\"file_pattern\":\"lib/special\","
                                        "\"limit\":5}");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1"));
    ASSERT_NOT_NULL(strstr(inner, "Holder.needle_special"));
    free(inner);
    /* Path filter alone, no label. */
    inner = bm25_search_args(srv, "{\"project\":\"bf-labelpath\",\"query\":\"needle\","
                                  "\"file_pattern\":\"lib/special\",\"limit\":5}");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1"));
    ASSERT_NOT_NULL(strstr(inner, "Holder.needle_special"));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_identifier_match_outranks_prose_only_match_issue518) {
    /* Same label boost on both, so the order is decided by column weights. */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "prose-rank";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/prose-rank");
    cbm_node_t by_name = prose_node(proj, "Function", "reconcile", "pr.a.reconcile", "a.c", NULL);
    ASSERT_TRUE(cbm_store_upsert_node(st, &by_name) > 0);
    cbm_node_t by_body = prose_node(proj, "Function", "zzz", "pr.b.zzz", "b.c",
                                    "{\"docstring\":\"reconcile the ledger\"}");
    ASSERT_TRUE(cbm_store_upsert_node(st, &by_body) > 0);
    ASSERT_EQ(cbm_store_fts_rebuild(st), CBM_STORE_OK);

    char *inner = prose_search(srv, proj, "reconcile");
    ASSERT_NOT_NULL(inner);
    const char *name_hit = strstr(inner, "pr.a.reconcile");
    const char *body_hit = strstr(inner, "pr.b.zzz");
    ASSERT_NOT_NULL(name_hit);
    ASSERT_NOT_NULL(body_hit);        /* the prose-only match still SURFACES ... */
    ASSERT_TRUE(name_hit < body_hit); /* ... but never above the identifier */
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* An unlabelled BM25 query never ranks File, Folder, Variable or Project nodes
 * (they match almost any token through their path), but an explicit label
 * naming one of them must be served: those nodes are in nodes_fts, and
 * excluding them there too answered `query=config label=Folder` with 0 rows
 * (upstream #2386). One node per label shares the query tokens with a
 * Function. */
static cbm_mcp_server_t *setup_bm25_unranked_labels_server(const char *proj) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/bm25-noise");
    struct {
        const char *label, *name, *qn, *file;
    } rows[] = {
        {"Function", "loadconfig", "bm25-noise.app.loadconfig", "app/config.py"},
        {"File", "__file__", "bm25-noise.app.config.py", "app/config.py"},
        {"Folder", "config", "bm25-noise.app.config", "app/config"},
        {"Variable", "CONFIG_PATH", "bm25-noise.app.config.CONFIG_PATH", "app/config.py"},
        {"Project", "bm25-noise", "bm25-noise", ""},
    };
    for (auto &row : rows) {
        cbm_node_t n = prose_node(proj, row.label, row.name, row.qn, row.file, NULL);
        cbm_store_upsert_node(st, &n);
    }
    cbm_store_fts_rebuild(st);
    return srv;
}

TEST(bm25_serves_unranked_labels_when_named) {
    cbm_mcp_server_t *srv = setup_bm25_unranked_labels_server("bm25-noise");
    ASSERT_NOT_NULL(srv);
    static const struct {
        const char *label, *qn;
    } named[] = {
        {"File", "\"qualified_name\":\"bm25-noise.app.config.py\",\"label\":\"File\""},
        {"Folder", "\"qualified_name\":\"bm25-noise.app.config\",\"label\":\"Folder\""},
        {"Variable",
         "\"qualified_name\":\"bm25-noise.app.config.CONFIG_PATH\",\"label\":\"Variable\""},
        {"Project", "\"qualified_name\":\"bm25-noise\",\"label\":\"Project\""},
    };
    for (const auto &want : named) {
        char *inner = bm25_find_search(srv, "bm25-noise", "noise config", want.label);
        ASSERT_NOT_NULL(inner);
        ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
        ASSERT_NOT_NULL(strstr(inner, want.qn));
        ASSERT_NOT_NULL(strstr(inner, "\"total\":1,"));
        ASSERT_NULL(strstr(inner, "\"hint\""));
        free(inner);
    }

    /* Without a label the four stay out of the ranking: only the Function. */
    char *inner = bm25_find_search(srv, "bm25-noise", "noise config", NULL);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"qualified_name\":\"bm25-noise.app.loadconfig\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1,"));
    ASSERT_NULL(strstr(inner, "\"File\""));
    ASSERT_NULL(strstr(inner, "\"Folder\""));
    ASSERT_NULL(strstr(inner, "\"Variable\""));
    ASSERT_NULL(strstr(inner, "\"Project\""));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Labels are case-sensitive. A BM25 query whose label no node carries as
 * spelled answers 0 rows like the structural path does, but never silently:
 * the hint names the stored spelling, or get_graph_schema when the label is
 * unknown. An existing label with no matching row is a true zero: no hint. */
TEST(bm25_zero_hint_names_the_label) {
    cbm_mcp_server_t *srv = setup_bm25_unranked_labels_server("bm25-noise-hint");
    ASSERT_NOT_NULL(srv);

    char *inner = bm25_find_search(srv, "bm25-noise-hint", "config", "folder");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":0,"));
    ASSERT_NOT_NULL(strstr(inner, "\"hint\":"));
    ASSERT_NOT_NULL(strstr(inner, "retry with label=\\\"Folder\\\""));
    free(inner);

    inner = bm25_find_search(srv, "bm25-noise-hint", "config", "Widget");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":0,"));
    ASSERT_NOT_NULL(strstr(inner, "get_graph_schema"));
    free(inner);

    inner = bm25_find_search(srv, "bm25-noise-hint", "zzznomatch", "Function");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":0,"));
    ASSERT_NULL(strstr(inner, "\"hint\""));
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_searches_legacy_four_column_fts_without_error_issue518) {
    /* No format bump: a database whose nodes_fts predates `body` is opened by
     * this binary. The five-weight bm25() must be inert there, not an error. */
    char *td = th_mktempdir("cbm_mcp_legacy_fts");
    ASSERT_NOT_NULL(td);
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", td);
    /* cbm_mcp_server_new(project) opens <cache_dir>/<project>.db, so seeding the
     * legacy table THERE puts the server on a pre-body database, the same way a
     * real upgrade finds one. */
    char *saved_cache = getenv("CBM_CACHE_DIR") ? strdup(getenv("CBM_CACHE_DIR")) : NULL;
    cbm_setenv("CBM_CACHE_DIR", dir, 1);
    const char *proj = "legacyfts";
    char dbpath[512];
    snprintf(dbpath, sizeof(dbpath), "%s/%s.db", dir, proj);

    sqlite3 *raw = NULL;
    ASSERT_EQ(sqlite3_open(dbpath, &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw,
                           "CREATE VIRTUAL TABLE nodes_fts USING fts5("
                           "  name, qualified_name, label, file_path,"
                           "  content='', tokenize='unicode61 remove_diacritics 2');",
                           NULL, NULL, NULL),
              SQLITE_OK);
    sqlite3_close(raw);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(proj);
    if (saved_cache) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache, 1);
        free(saved_cache);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, dir);
    cbm_node_t fn = prose_node(proj, "Function", "reconcile", "legacy.a.reconcile", "a.c",
                               "{\"docstring\":\"prose that cannot be indexed here\"}");
    ASSERT_TRUE(cbm_store_upsert_node(st, &fn) > 0);
    ASSERT_EQ(cbm_store_fts_rebuild(st), CBM_STORE_OK);

    char *inner = prose_search(srv, proj, "reconcile");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
    ASSERT_NOT_NULL(strstr(inner, "legacy.a.reconcile"));
    free(inner);

    /* Prose is absent rather than broken — a degrade, not a failure. */
    inner = prose_search(srv, proj, "indexed");
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "legacy.a.reconcile"));
    free(inner);

    cbm_mcp_server_free(srv);
    th_rmtree(dir);
    PASS();
}

/* Leak regression: trace_path by a qualified name resolves only through the
 * qualified_name fallback. The bare-name lookup that precedes it returns a
 * heap array even for zero rows (find_nodes_generic allocates its initial
 * capacity up front), and the fallback used to overwrite that pointer —
 * leaking ~1 KB per call for the daemon's lifetime. The sanitizer lanes
 * (LSan: default-on under Linux ASan, `make -f Makefile.cbm test-lsan` on
 * macOS) report the leak at exit; the assertions pin that this test really
 * takes the fallback path. */
TEST(tool_trace_call_path_qn_fallback_frees_name_miss) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "qnfb-proj";
    const char *qn = "qnfb-proj.src.qnfb_entry";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/qnfb");
    cbm_node_t entry = {.project = proj,
                        .label = "Function",
                        .name = "qnfb_entry",
                        .qualified_name = qn,
                        .file_path = "src/qnfb.c",
                        .start_line = 1,
                        .end_line = 10};
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "qnfb_callee",
                         .qualified_name = "qnfb-proj.src.qnfb_callee",
                         .file_path = "src/qnfb.c",
                         .start_line = 20,
                         .end_line = 30};
    int64_t id_entry = cbm_store_upsert_node(st, &entry);
    int64_t id_callee = cbm_store_upsert_node(st, &callee);
    ASSERT_GT(id_entry, 0);
    ASSERT_GT(id_callee, 0);
    cbm_edge_t e = {
        .project = proj, .source_id = id_entry, .target_id = id_callee, .type = "CALLS"};
    cbm_store_insert_edge(st, &e);

    /* Precondition: the qualified name is NOT a bare name, so the handler's
     * first lookup misses and the fallback is the only way to resolve it. */
    cbm_node_t *by_name = NULL;
    int by_name_count = -1;
    ASSERT_EQ(cbm_store_find_nodes_by_name(st, proj, qn, &by_name, &by_name_count), CBM_STORE_OK);
    ASSERT_EQ(by_name_count, 0);
    cbm_store_free_nodes(by_name, by_name_count);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":63,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\",\"arguments\":{\"function_name\":"
             "\"qnfb-proj.src.qnfb_entry\",\"project\":\"qnfb-proj\",\"direction\":\"outbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "function not found"));
    /* resolved through the fallback -> its outbound CALLS edge shows */
    ASSERT_NOT_NULL(strstr(inner, "qnfb_callee"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Tie rule for the C-macro namespace (PR C1): a typedef and its rename macro
 * (`typedef struct state_s\n    state_t;` + `#define state_t NS(state_t)`) are
 * two nodes with one name, `<module>.state_t` and `<module>.state_t#macro`, and
 * here the same line span. The name resolves to the definition: without the
 * macro ranking below it, the two tie and trace_path answers "ambiguous". */
TEST(tool_trace_path_definition_beats_c_macro_c1) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "tie-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/tie");
    cbm_node_t type = {.project = proj,
                       .label = "Type",
                       .name = "state_t",
                       .qualified_name = "tie-proj.xxhash.state_t",
                       .file_path = "xxhash.h",
                       .start_line = 653,
                       .end_line = 654};
    cbm_node_t macro = {.project = proj,
                        .label = "Macro",
                        .name = "state_t",
                        .qualified_name = "tie-proj.xxhash.state_t#macro",
                        .file_path = "xxhash.h",
                        .start_line = 429,
                        .end_line = 430}; /* equal span: a tie without the rule */
    ASSERT_GT(cbm_store_upsert_node(st, &type), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &macro), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\","
             "\"arguments\":{\"function_name\":\"state_t\",\"project\":\"tie-proj\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "ambiguous"));
    ASSERT_NULL(strstr(inner, "suggestions"));
    ASSERT_NULL(strstr(inner, "function not found"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}


#ifdef CBM_ENABLE_TEST_SEAMS
/* ── In-process search_code scan (upstream c9cacdf0, fork seam) ──────
 * The scoped scan used to shell out to `xargs grep -Hn` and now runs in
 * process on POSIX. These cases pin its records to the `grep -Hn` shape,
 * file order, binary handling and the --include globs of the platform grep. */
#ifndef _WIN32
typedef struct {
    char dir[256];
    char list[512];
    char files[6][512];
    int count;
} scan_fixture_t;

static bool scan_fixture_open(scan_fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    const char *tmp = th_mktempdir("cbm_scan");
    if (!tmp) {
        return false;
    }
    snprintf(fx->dir, sizeof(fx->dir), "%s", tmp);
    snprintf(fx->list, sizeof(fx->list), "%s/list", tmp);
    return true;
}

/* Add a file holding exactly `length` bytes (NUL bytes allowed). */
static bool scan_fixture_add(scan_fixture_t *fx, const char *name, const char *data,
                             size_t length) {
    if (fx->count >= 6) {
        return false;
    }
    char dir[sizeof(fx->dir)];
    memcpy(dir, fx->dir, sizeof(dir));
    char *path = fx->files[fx->count];
    snprintf(path, sizeof(fx->files[0]), "%s/%s", dir, name);
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        return false;
    }
    bool ok = fwrite(data, 1, length, fp) == length;
    ok = fclose(fp) == 0 && ok;
    fx->count += ok ? 1 : 0;
    return ok;
}

/* Write the scoped file list as search_code does (NUL records); `extra`
 * names one more path that need not exist. */
static bool scan_fixture_list(const scan_fixture_t *fx, const char *extra) {
    FILE *fp = fopen(fx->list, "wb");
    if (!fp) {
        return false;
    }
    bool ok = true;
    for (int i = 0; i < fx->count; i++) {
        ok = ok && fputs(fx->files[i], fp) != EOF && fputc('\0', fp) != EOF;
    }
    if (extra) {
        ok = ok && fputs(extra, fp) != EOF && fputc('\0', fp) != EOF;
    }
    return fclose(fp) == 0 && ok;
}

static char *scan_fixture_run(const scan_fixture_t *fx, const char *pattern, bool use_regex,
                              const char *file_pattern, int max_records) {
    return cbm_mcp_search_scan_for_test(fx->list, pattern, use_regex, file_pattern, max_records);
}

/* Append one expected record to `buf`. */
static void scan_expect(char *buf, size_t cap, const char *path, int line, const char *content) {
    size_t used = strlen(buf);
    snprintf(buf + used, cap - used, "%s:%d:%s\n", path, line, content);
}
#endif

TEST(search_code_scan_in_process_writes_grep_records) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows keeps the Select-String scan");
#else
    scan_fixture_t fx;
    ASSERT_TRUE(scan_fixture_open(&fx));
    /* The last line has no newline and line 3 is empty. */
    static const char a[] = "alpha\nbeta gamma\n\nalpha beta\nlast alpha";
    static const char b[] = "nothing\nalpha\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "a.txt", a, sizeof(a) - 1));
    ASSERT_TRUE(scan_fixture_add(&fx, "b.txt", b, sizeof(b) - 1));
    ASSERT_TRUE(scan_fixture_list(&fx, NULL));
    const char *pa = fx.files[0];
    const char *pb = fx.files[1];
    char want[4096];

    /* Literal: every matching line, file order, then line order. */
    want[0] = '\0';
    scan_expect(want, sizeof(want), pa, 1, "alpha");
    scan_expect(want, sizeof(want), pa, 4, "alpha beta");
    scan_expect(want, sizeof(want), pa, 5, "last alpha");
    scan_expect(want, sizeof(want), pb, 2, "alpha");
    char *got = scan_fixture_run(&fx, "alpha", false, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, want);
    free(got);

    /* A multi-line pattern is one pattern per line, as with grep -f. */
    want[0] = '\0';
    scan_expect(want, sizeof(want), pa, 2, "beta gamma");
    scan_expect(want, sizeof(want), pa, 4, "alpha beta");
    got = scan_fixture_run(&fx, "gamma\nbeta", false, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, want);
    free(got);

    /* An empty pattern matches every line, the empty one included. */
    want[0] = '\0';
    scan_expect(want, sizeof(want), pa, 1, "alpha");
    scan_expect(want, sizeof(want), pa, 2, "beta gamma");
    scan_expect(want, sizeof(want), pa, 3, "");
    scan_expect(want, sizeof(want), pa, 4, "alpha beta");
    scan_expect(want, sizeof(want), pa, 5, "last alpha");
    scan_expect(want, sizeof(want), pb, 1, "nothing");
    scan_expect(want, sizeof(want), pb, 2, "alpha");
    got = scan_fixture_run(&fx, "", false, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, want);
    free(got);

    /* Extended regex, anchored per line. */
    want[0] = '\0';
    scan_expect(want, sizeof(want), pa, 1, "alpha");
    scan_expect(want, sizeof(want), pa, 4, "alpha beta");
    scan_expect(want, sizeof(want), pa, 5, "last alpha");
    scan_expect(want, sizeof(want), pb, 2, "alpha");
    got = scan_fixture_run(&fx, "^(alpha|last)", true, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, want);
    free(got);

    /* `$` is the line end, never a later line's. */
    want[0] = '\0';
    scan_expect(want, sizeof(want), pa, 2, "beta gamma");
    got = scan_fixture_run(&fx, "a gamma$", true, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, want);
    free(got);

    /* No match, and an invalid regex (grep -E refused it): no records. */
    got = scan_fixture_run(&fx, "zzqqxx", false, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, "");
    free(got);
    got = scan_fixture_run(&fx, "(alpha", true, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, "");
    free(got);
    th_rmtree(fx.dir);
    PASS();
#endif
}

TEST(search_code_scan_in_process_binary_and_crlf) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows keeps the Select-String scan");
#else
    /* The scan takes its locale from the environment, as grep did: pin "C"
     * (bytewise) for the cases below, and restore the caller's at the end. */
    const char *lc_all = getenv("LC_ALL");
    char *saved_lc_all = lc_all ? strdup(lc_all) : NULL;
    ASSERT_EQ(setenv("LC_ALL", "C", 1), 0);
    scan_fixture_t fx;
    ASSERT_TRUE(scan_fixture_open(&fx));
    /* A NUL in the first 32 KiB marks the whole file binary: no records. */
    static const char bin[] = "alpha\n\0alpha\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "bin.dat", bin, sizeof(bin) - 1));
    /* A later NUL (past both greps' first buffer): BSD grep keeps printing
     * lines, GNU grep stops at the last complete line before it. */
    enum { FILLER_LINES = 12000 }; /* 10 bytes each: past a 96 KiB probe */
    size_t late_cap = (size_t)FILLER_LINES * 10 + 64;
    char *late = (char *)malloc(late_cap);
    ASSERT_NOT_NULL(late);
    size_t used = 0;
    for (int i = 0; i < FILLER_LINES; i++) {
        memcpy(late + used, "xxxxxxxxx\n", 10);
        used += 10;
    }
    static const char tail[] = "alpha one\nalpha two\0\nalpha three\n";
    memcpy(late + used, tail, sizeof(tail) - 1);
    used += sizeof(tail) - 1;
    ASSERT_TRUE(scan_fixture_add(&fx, "late.txt", late, used));
    free(late);
    static const char crlf[] = "alpha\r\nbeta\r\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "crlf.txt", crlf, sizeof(crlf) - 1));
    /* Bytes that are not UTF-8 are matched like any other. */
    static const char latin1[] = "caf\xe9 alpha\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "latin1.txt", latin1, sizeof(latin1) - 1));
    ASSERT_TRUE(scan_fixture_list(&fx, NULL));
    char want[4096];

    /* The record keeps the line's CR; the result parser trims it. */
    want[0] = '\0';
    scan_expect(want, sizeof(want), fx.files[1], FILLER_LINES + 1, "alpha one");
#ifdef __APPLE__
    {
        /* BSD grep printed the NUL line whole and kept going. */
        size_t len = strlen(want);
        snprintf(want + len, sizeof(want) - len, "%s:%d:alpha two", fx.files[1],
                 FILLER_LINES + 2);
        len = strlen(want);
        want[len] = '\0'; /* the record's NUL byte ends the C string here */
    }
#endif
    char *got = scan_fixture_run(&fx, "alpha", false, NULL, 500);
    ASSERT_NOT_NULL(got);
#ifdef __APPLE__
    /* The records hold a NUL, so compare the text before it, then the rest. */
    ASSERT_STR_EQ(got, want);
#else
    scan_expect(want, sizeof(want), fx.files[2], 1, "alpha\r");
    scan_expect(want, sizeof(want), fx.files[3], 1, "caf\xe9 alpha");
    ASSERT_STR_EQ(got, want);
#endif
    free(got);

    /* `$` before a CR: grep sees the CR and does not match. */
    got = scan_fixture_run(&fx, "^beta$", true, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, "");
    free(got);

    /* Under a UTF-8 locale (the environment's, as grep inherited it) a line
     * that is not valid UTF-8 yields no record, and \w matches a non-ASCII
     * letter. Skipped where the host has no UTF-8 locale. */
    const char *utf8_names[] = {"C.UTF-8", "en_US.UTF-8", "C.utf8", "en_US.utf8"};
    const char *utf8 = NULL;
    for (const char *name : utf8_names) {
        locale_t probe = newlocale(LC_ALL_MASK, name, (locale_t)0);
        if (probe) {
            freelocale(probe);
            utf8 = name;
            break;
        }
    }
    if (utf8) {
        ASSERT_EQ(setenv("LC_ALL", utf8, 1), 0);
        got = scan_fixture_run(&fx, "alpha", false, NULL, 500);
        ASSERT_NOT_NULL(got);
        ASSERT_NULL(strstr(got, "latin1.txt:"));
        free(got);
        ASSERT_TRUE(scan_fixture_add(&fx, "word.txt", "class H\xc3\xa9llo(x)\n", 15));
        ASSERT_TRUE(scan_fixture_list(&fx, NULL));
        got = scan_fixture_run(&fx, "^class \\w+\\(x\\)", true, NULL, 500);
        ASSERT_NOT_NULL(got);
        ASSERT_NOT_NULL(strstr(got, "word.txt:1:"));
        free(got);
        ASSERT_EQ(setenv("LC_ALL", "C", 1), 0);
    }
    if (saved_lc_all) {
        setenv("LC_ALL", saved_lc_all, 1);
        free(saved_lc_all);
    } else {
        unsetenv("LC_ALL");
    }
    th_rmtree(fx.dir);
    PASS();
#endif
}

TEST(search_code_scan_in_process_limits_globs_and_literals) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows keeps the Select-String scan");
#else
    scan_fixture_t fx;
    ASSERT_TRUE(scan_fixture_open(&fx));
    static const char a[] = "alpha\nalpha\nalpha\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "a.c", a, sizeof(a) - 1));
    char sub[600];
    snprintf(sub, sizeof(sub), "%s/sub", fx.dir);
    ASSERT_EQ(th_mkdir_p(sub), 0);
    /* Literal-looking text the regexes below must not require. */
    static const char b[] = "abbcd\nab{2,3}cd\nxyzcd\nmodels.Model\nfoo bar\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "sub/b.h", b, sizeof(b) - 1));
    char want[4096];

    /* The record budget stops the scan, as the closed pipe stopped grep. */
    ASSERT_TRUE(scan_fixture_list(&fx, NULL));
    want[0] = '\0';
    scan_expect(want, sizeof(want), fx.files[0], 1, "alpha");
    scan_expect(want, sizeof(want), fx.files[0], 2, "alpha");
    char *got = scan_fixture_run(&fx, "alpha", false, NULL, 2);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, want);
    free(got);

    /* A listed file that cannot be read is skipped, as grep skipped it. */
    char missing[600];
    snprintf(missing, sizeof(missing), "%s/missing.txt", fx.dir);
    ASSERT_TRUE(scan_fixture_list(&fx, missing));
    got = scan_fixture_run(&fx, "zzqq", false, NULL, 500);
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, "");
    free(got);

    /* Regex candidates come from a literal every match contains: an
     * interval, a group with alternation, an escape and a bracket never
     * contribute text that a match may lack. */
    static const struct {
        const char *re;
        int line;
    } cases[] = {{"ab{2,3}cd", 1}, {"(ab|xyz)cd", 3}, {"ab\\{2,3\\}cd", 2},
                 {"[xy]yzcd", 3},  {"models\\.Mod", 4}, {"foo.*bar", 5}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        got = scan_fixture_run(&fx, cases[i].re, true, NULL, 500);
        ASSERT_NOT_NULL(got);
        char line_tag[32];
        snprintf(line_tag, sizeof(line_tag), ":%d:", cases[i].line);
        if (!strstr(got, line_tag)) {
            printf("  regex %s missed line %d: %s\n", cases[i].re, cases[i].line, got);
        }
        ASSERT_NOT_NULL(strstr(got, line_tag));
        free(got);
    }

    /* --include: the full path and the base name match on both greps; a
     * relative directory glob matches a path suffix only on GNU grep. */
    got = scan_fixture_run(&fx, "cd", false, "*.h", 500);
    ASSERT_NOT_NULL(got);
    ASSERT_NOT_NULL(strstr(got, "b.h:1:"));
    ASSERT_NULL(strstr(got, "a.c:"));
    free(got);
    got = scan_fixture_run(&fx, "alpha", false, "a.?", 500);
    ASSERT_NOT_NULL(got);
    ASSERT_NOT_NULL(strstr(got, "a.c:1:"));
    free(got);
    got = scan_fixture_run(&fx, "cd", false, "sub/*.h", 500);
    ASSERT_NOT_NULL(got);
#ifdef __APPLE__
    ASSERT_STR_EQ(got, "");
#else
    ASSERT_NOT_NULL(strstr(got, "b.h:1:"));
#endif
    free(got);
    th_rmtree(fx.dir);
    PASS();
#endif
}

/* Enough files for the threaded scan: the records still come in list order,
 * file by file, and the record budget cuts them exactly where a sequential
 * scan would, including inside a file. */
TEST(search_code_scan_in_process_threads_keep_list_order) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows keeps the Select-String scan");
#else
    enum { FILES = 120, LINES = 3 };
    char *dir = th_mktempdir("cbm_scan_par");
    ASSERT_NOT_NULL(dir);
    char list[600];
    snprintf(list, sizeof(list), "%s/list", dir);
    FILE *lf = fopen(list, "wb");
    ASSERT_NOT_NULL(lf);
    std::string want_all;
    for (int i = 0; i < FILES; i++) {
        /* Uneven sizes so the threads finish out of order. */
        char path[700];
        snprintf(path, sizeof(path), "%s/f%03d.c", dir, (i * 37) % FILES);
        FILE *fp = fopen(path, "wb");
        ASSERT_NOT_NULL(fp);
        for (int pad = 0; pad < ((i * 7919) % 13) * 200; pad++) {
            fputs("filler line without the word\n", fp);
        }
        int base = ((i * 7919) % 13) * 200;
        for (int l = 0; l < LINES; l++) {
            fprintf(fp, "alpha %d %d\n", i, l);
            char rec[800];
            snprintf(rec, sizeof(rec), "%s:%d:alpha %d %d\n", path, base + l + 1, i, l);
            want_all += rec;
        }
        fclose(fp);
        fputs(path, lf);
        fputc('\0', lf);
    }
    fclose(lf);
    char *got = cbm_mcp_search_scan_for_test(list, "alpha", false, NULL, FILES * LINES + 10);
    ASSERT_NOT_NULL(got);
    ASSERT_TRUE(want_all == got);
    free(got);
    /* A budget that ends inside the 17th file. */
    int budget = 16 * LINES + 2;
    size_t cut = 0;
    for (int r = 0; r < budget; r++) {
        cut = want_all.find('\n', cut) + 1;
    }
    got = cbm_mcp_search_scan_for_test(list, "alpha", false, NULL, budget);
    ASSERT_NOT_NULL(got);
    ASSERT_TRUE(want_all.substr(0, cut) == got);
    free(got);
    got = cbm_mcp_search_scan_for_test(list, "alpha [0-9]+ 2$", true, NULL, 500);
    ASSERT_NOT_NULL(got);
    int lines = 0;
    for (const char *p = got; *p; p++) {
        lines += *p == '\n';
    }
    ASSERT_EQ(lines, FILES);
    free(got);
    th_rmtree(dir);
    PASS();
#endif
}

/* A matching line longer than the 2 KiB record reader is cut to what that
 * reader holds: one record of at most 2046 bytes plus its newline, starting
 * with the line's own text, and no stray tail. */
TEST(search_code_scan_in_process_caps_long_records) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows keeps the Select-String scan");
#else
    scan_fixture_t fx;
    ASSERT_TRUE(scan_fixture_open(&fx));
    std::string line = "needle_long_line ";
    line += std::string(100000, 'q');
    line += " tail:7:needle_long_line\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "min.js", line.data(), line.size()));
    ASSERT_TRUE(scan_fixture_list(&fx, NULL));
    char *got = scan_fixture_run(&fx, "needle_long_line", false, NULL, 500);
    ASSERT_NOT_NULL(got);
    size_t got_len = strlen(got);
    std::string prefix = std::string(fx.files[0]) + ":1:needle_long_line qqq";
    bool starts = strncmp(got, prefix.c_str(), prefix.size()) == 0;
    int records = 0;
    for (const char *p = got; *p; p++) {
        records += *p == '\n';
    }
    free(got);
    th_rmtree(fx.dir);
    ASSERT_TRUE(starts);
    ASSERT_EQ(records, 1);
    ASSERT_TRUE(got_len <= (size_t)CBM_SZ_2K - 1);
    PASS();
#endif
}

/* The required-literal prefilter takes a multi-byte character as one unit:
 * under a UTF-8 locale `fooé*bar` matches "foobar", so é's lead byte must not
 * be required. Skipped where the host has no UTF-8 locale. */
TEST(search_code_scan_in_process_utf8_quantifier_prefilter) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows keeps the Select-String scan");
#else
    const char *utf8_names[] = {"C.UTF-8", "en_US.UTF-8", "C.utf8", "en_US.utf8"};
    const char *utf8 = NULL;
    for (const char *name : utf8_names) {
        locale_t probe = newlocale(LC_ALL_MASK, name, (locale_t)0);
        if (probe) {
            freelocale(probe);
            utf8 = name;
            break;
        }
    }
    if (!utf8) {
        SKIP_PLATFORM("no UTF-8 locale on this host");
    }
    const char *lc_all = getenv("LC_ALL");
    char *saved_lc_all = lc_all ? strdup(lc_all) : NULL;
    ASSERT_EQ(setenv("LC_ALL", utf8, 1), 0);
    scan_fixture_t fx;
    ASSERT_TRUE(scan_fixture_open(&fx));
    static const char text[] = "foobar\nfoo\xc3\xa9" "bar\nfoo\xc3\xa9\xc3\xa9" "bar\nfoo bar\n";
    ASSERT_TRUE(scan_fixture_add(&fx, "u.txt", text, sizeof(text) - 1));
    ASSERT_TRUE(scan_fixture_list(&fx, NULL));
    char *star = scan_fixture_run(&fx, "foo\xc3\xa9*bar", true, NULL, 500);
    char *plus = scan_fixture_run(&fx, "foo\xc3\xa9+bar", true, NULL, 500);
    int star_records = 0;
    int plus_records = 0;
    for (const char *p = star ? star : ""; *p; p++) {
        star_records += *p == '\n';
    }
    for (const char *p = plus ? plus : ""; *p; p++) {
        plus_records += *p == '\n';
    }
    bool star_has_plain = star && strstr(star, ":1:foobar\n");
    free(star);
    free(plus);
    th_rmtree(fx.dir);
    if (saved_lc_all) {
        setenv("LC_ALL", saved_lc_all, 1);
        free(saved_lc_all);
    } else {
        unsetenv("LC_ALL");
    }
    ASSERT_TRUE(star_has_plain);
    ASSERT_EQ(star_records, 3);
    ASSERT_EQ(plus_records, 2);
    PASS();
#endif
}
#endif


/* ── search_code `context` bounds (upstream 02bc9f25) ────────────────
 * `context` is clamped to 0..200 at the handler and again where the window is
 * computed. The fixture file is much longer than the bound so the window is
 * observable. */
enum { CTX_FIXTURE_LINES = 1000, CTX_FIXTURE_NEEDLE_LINE = 500, CTX_BOUND = 200 };

static bool write_context_fixture(const char *tmp, char *path, size_t path_sz) {
    snprintf(path, path_sz, "%s/project/long.md", tmp);
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        return false;
    }
    for (int line = 1; line <= CTX_FIXTURE_LINES; line++) {
        if (line == CTX_FIXTURE_NEEDLE_LINE) {
            fprintf(fp, "needle-context-window\n");
        } else {
            fprintf(fp, "line %04d\n", line);
        }
    }
    return fclose(fp) == 0;
}

static bool upsert_context_fixture_node(cbm_mcp_server_t *srv) {
    cbm_store_t *st = cbm_mcp_server_store(srv);
    if (!st) {
        return false;
    }
    cbm_node_t node = {.project = "test-project",
                       .label = "Section",
                       .name = "long",
                       .qualified_name = "test-project.long",
                       .file_path = "long.md",
                       .start_line = 1,
                       .end_line = CTX_FIXTURE_LINES};
    return cbm_store_upsert_node(st, &node) > 0;
}

/* results[0] of a search_code answer with the given `context`; *doc_out owns it. */
static yyjson_val *search_code_context_result(cbm_mcp_server_t *srv, const char *context_value,
                                              yyjson_doc **doc_out, char **inner_out) {
    *doc_out = NULL;
    *inner_out = NULL;
    char req[256];
    snprintf(req, sizeof(req),
             "{\"project\":\"test-project\",\"pattern\":\"needle-context-window\","
             "\"context\":%s,\"limit\":5,\"max_bytes\":0}",
             context_value);
    char *resp = cbm_mcp_handle_tool(srv, "search_code", req);
    if (!resp) {
        return NULL;
    }
    *inner_out = extract_text_content(resp);
    free(resp);
    if (!*inner_out) {
        return NULL;
    }
    *doc_out = yyjson_read(*inner_out, strlen(*inner_out), 0);
    if (!*doc_out) {
        return NULL;
    }
    yyjson_val *results = yyjson_obj_get(yyjson_doc_get_root(*doc_out), "results");
    return results && yyjson_arr_size(results) > 0 ? yyjson_arr_get(results, 0) : NULL;
}

static int count_newlines_in(const char *s) {
    int n = 0;
    for (; *s; s++) {
        n += *s == '\n';
    }
    return n;
}

TEST(search_code_context_window_is_bounded) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    char fixture[512];
    ASSERT_TRUE(write_context_fixture(tmp, fixture, sizeof(fixture)));
    ASSERT_TRUE(upsert_context_fixture_node(srv));

    /* Far above the bound: the window is match +/- 200, not the whole file. */
    yyjson_doc *doc = NULL;
    char *inner = NULL;
    yyjson_val *r0 = search_code_context_result(srv, "100000", &doc, &inner);
    ASSERT_NOT_NULL(r0);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r0, "context_start")),
              CTX_FIXTURE_NEEDLE_LINE - CTX_BOUND);
    const char *text = yyjson_get_str(yyjson_obj_get(r0, "context"));
    ASSERT_NOT_NULL(text);
    ASSERT_EQ(count_newlines_in(text), 2 * CTX_BOUND + 1);
    ASSERT_EQ(strncmp(text, "line 0300\n", 10), 0);
    ASSERT_NOT_NULL(strstr(text, "\nneedle-context-window\n"));
    ASSERT_NOT_NULL(strstr(text, "\nline 0700\n"));
    ASSERT_NULL(strstr(text, "line 0701"));
    yyjson_doc_free(doc);
    free(inner);

    /* Inside the bound the window is unchanged. */
    r0 = search_code_context_result(srv, "3", &doc, &inner);
    ASSERT_NOT_NULL(r0);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r0, "context_start")), CTX_FIXTURE_NEEDLE_LINE - 3);
    text = yyjson_get_str(yyjson_obj_get(r0, "context"));
    ASSERT_NOT_NULL(text);
    ASSERT_EQ(count_newlines_in(text), 7);
    ASSERT_EQ(strncmp(text, "line 0497\n", 10), 0);
    yyjson_doc_free(doc);
    free(inner);

    unlink(fixture);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(search_code_context_extreme_values_answer_normally) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    char fixture[512];
    ASSERT_TRUE(write_context_fixture(tmp, fixture, sizeof(fixture)));
    ASSERT_TRUE(upsert_context_fixture_node(srv));

    /* The largest value the argument can carry behaves exactly like the bound. */
    yyjson_doc *doc = NULL;
    char *inner = NULL;
    yyjson_val *r0 = search_code_context_result(srv, "2147483647", &doc, &inner);
    ASSERT_NOT_NULL(r0);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r0, "context_start")),
              CTX_FIXTURE_NEEDLE_LINE - CTX_BOUND);
    const char *text = yyjson_get_str(yyjson_obj_get(r0, "context"));
    ASSERT_NOT_NULL(text);
    ASSERT_EQ(count_newlines_in(text), 2 * CTX_BOUND + 1);
    yyjson_doc_free(doc);
    free(inner);

    /* A negative value means no context, exactly like 0: a normal answer. */
    r0 = search_code_context_result(srv, "-5", &doc, &inner);
    ASSERT_NOT_NULL(r0);
    ASSERT_NULL(yyjson_obj_get(r0, "context"));
    yyjson_doc_free(doc);
    free(inner);

    unlink(fixture);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(search_code_rejects_quote_in_file_pattern) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* Both quote characters are rejected before any file is scanned. */
    static const char *const patterns[] = {"*.go\\\"", "*.go'"};
    for (size_t p = 0; p < sizeof(patterns) / sizeof(patterns[0]); p++) {
        char req[256];
        snprintf(req, sizeof(req),
                 "{\"project\":\"test-project\",\"pattern\":\"HandleRequest\","
                 "\"file_pattern\":\"%s\"}",
                 patterns[p]);
        char *response = cbm_mcp_handle_tool(srv, "search_code", req);
        ASSERT_NOT_NULL(response);
        char *inner = extract_text_content(response);
        free(response);
        ASSERT_NOT_NULL(inner);
        ASSERT_NOT_NULL(strstr(inner, "path or file_pattern contains invalid characters"));
        free(inner);
    }
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* issue #2836: a file_pattern with '/' matched only the basename (macOS) or a
 * path suffix (Linux), so a directory-scoped glob ("*.c" under src/cli) silently
 * returned 0 results while search_graph matches the repo-relative path. */
TEST(search_code_file_pattern_matches_repo_relative_path_issue2836) {
    char tmp[CBM_SZ_512];
    snprintf(tmp, sizeof(tmp), "%s/cbm-search-fp-path-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char src_dir[CBM_SZ_1K];
    char cli_dir[CBM_SZ_1K];
    char main_path[CBM_SZ_1K];
    char watcher_path[CBM_SZ_1K];
    snprintf(src_dir, sizeof(src_dir), "%s/src", tmp);
    snprintf(cli_dir, sizeof(cli_dir), "%s/src/cli", tmp);
    snprintf(main_path, sizeof(main_path), "%s/src/main.c", tmp);
    snprintf(watcher_path, sizeof(watcher_path), "%s/src/cli/watcher.c", tmp);
    ASSERT_TRUE(cbm_mkdir_p(cli_dir, 0700));
    ASSERT_EQ(th_write_file(main_path, "int FP_PATH_NEEDLE = 1;\n"), 0);
    ASSERT_EQ(th_write_file(watcher_path, "int FP_PATH_NEEDLE = 2;\n"), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "search-fp-path";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, tmp), CBM_STORE_OK);
    cbm_node_t main_file = {.project = project,
                            .label = "File",
                            .name = "main.c",
                            .qualified_name = "search-fp-path.src.main.c",
                            .file_path = "src/main.c"};
    cbm_node_t watcher_file = {.project = project,
                               .label = "File",
                               .name = "watcher.c",
                               .qualified_name = "search-fp-path.src.cli.watcher.c",
                               .file_path = "src/cli/watcher.c"};
    ASSERT_GT(cbm_store_upsert_node(store, &main_file), 0);
    ASSERT_GT(cbm_store_upsert_node(store, &watcher_file), 0);

    static const struct {
        const char *file_pattern;
        const char *expect;
        bool hint;
    } cases[] = {
        {"src/cli/*.c", "\"total_grep_matches\":1", false},
        {"src/**/*.c", "\"total_grep_matches\":2", false}, /* ** spans zero dirs */
        {"**/cli/*.c", "\"total_grep_matches\":1", false},
        {"src/cli/", "\"total_grep_matches\":1", false},  /* no wildcard: substring */
        {"watcher.c", "\"total_grep_matches\":1", false}, /* basename unchanged */
        {"*.c", "\"total_grep_matches\":2", false},
        {"lib/*.c", "\"total_grep_matches\":0", true},
    };
    bool ok = true;
    for (const auto &c : cases) {
        char args[CBM_SZ_512];
        snprintf(args, sizeof(args),
                 "{\"pattern\":\"FP_PATH_NEEDLE\",\"project\":\"search-fp-path\","
                 "\"file_pattern\":\"%s\"}",
                 c.file_pattern);
        char *response = cbm_mcp_handle_tool(srv, "search_code", args);
        char *inner = response ? extract_text_content(response) : NULL;
        bool case_ok = inner && strstr(inner, c.expect) &&
                       (strstr(inner, "use path_filter") != NULL) == c.hint;
        if (!case_ok) {
            fprintf(stderr, "file_pattern %s: %s\n", c.file_pattern, inner ? inner : "(null)");
            ok = false;
        }
        free(inner);
        free(response);
    }

    cbm_mcp_server_free(srv);
    cbm_unlink(watcher_path);
    cbm_unlink(main_path);
    cbm_rmdir(cli_dir);
    cbm_rmdir(src_dir);
    cbm_rmdir(tmp);
    ASSERT_TRUE(ok);
    PASS();
}

/* ── search_code: every match resolves inside the project root ─────────
 * search_code returns the lines its scan opened. The scoped file list is
 * built from the index, and an indexed path that now passes through a
 * directory link still looks like a regular file to lstat, so grep opens
 * and reports the link target. Reading a result's source already goes
 * through cbm_path_within_root (attach_result_source); the match itself
 * must pass the same check in every output mode.
 *
 * POSIX only: the fixture needs symbolic links. Windows: creating a link
 * or junction from a test needs CreateSymbolicLinkW (a privilege unless
 * developer mode is on) or a junction helper the test tree does not have,
 * and a Windows run of these cases was not attempted in this change, so
 * they skip with that reason rather than sit as an unexplained red. */
#ifndef _WIN32
typedef struct {
    char root[CBM_SZ_512];
    char outside[CBM_SZ_512];
} search_root_fixture_t;

/* Layout (every line that matters carries ROOTCHECK_NEEDLE):
 *   <root>/main.c                      ordinary file, Variable INSIDE_SYMBOL
 *   <root>/inner/same.c                ordinary file, reached via the links
 *   <root>/alias -> inner              directory link that stays inside
 *   <root>/mirror.c -> inner/same.c    file link that stays inside
 *   <root>/link.c -> <outside>/far.c   file link that leaves the root
 *   <root>/lib -> <outside>/dir        directory link that leaves the root
 *   <outside>/dir/deep.c               raw hit through the directory link
 *   <outside>/dir/sym.c                graph hit (Variable FAR_DIR_SYMBOL) */
static bool search_root_fixture_create(search_root_fixture_t *fx) {
    snprintf(fx->root, sizeof(fx->root), "%s/cbm_srch_root_XXXXXX", cbm_tmpdir());
    snprintf(fx->outside, sizeof(fx->outside), "%s/cbm_srch_outside_XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(fx->root) || !cbm_mkdtemp(fx->outside)) {
        return false;
    }
    char path[CBM_SZ_1K];
    char target[CBM_SZ_1K];
    snprintf(path, sizeof(path), "%s/main.c", fx->root);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_INSIDE = 1;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/inner/same.c", fx->root);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_INNER = 4;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/alias", fx->root);
    if (symlink("inner", path) != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/mirror.c", fx->root);
    if (symlink("inner/same.c", path) != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/far.c", fx->outside);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_FAR_FILE = 2;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/dir/deep.c", fx->outside);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_FAR_DIR = 3;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/dir/sym.c", fx->outside);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_FAR_SYM = 5;\n") != 0) {
        return false;
    }
    snprintf(target, sizeof(target), "%s/far.c", fx->outside);
    snprintf(path, sizeof(path), "%s/link.c", fx->root);
    if (symlink(target, path) != 0) {
        return false;
    }
    snprintf(target, sizeof(target), "%s/dir", fx->outside);
    snprintf(path, sizeof(path), "%s/lib", fx->root);
    return symlink(target, path) == 0;
}

static void search_root_fixture_destroy(search_root_fixture_t *fx) {
    /* Unlink the links first so the tree removal never descends through one. */
    static const char *const links[] = {"alias", "mirror.c", "link.c", "lib"};
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
        char path[CBM_SZ_1K];
        snprintf(path, sizeof(path), "%s/%s", fx->root, links[i]);
        (void)unlink(path);
    }
    (void)th_rmtree(fx->root);
    (void)th_rmtree(fx->outside);
}

/* File nodes as a stale index holds them: the link targets were ordinary
 * directories and files when they were indexed (discovery itself never
 * follows a link). inner/same.c is deliberately absent so its line can only
 * be reached through alias/ or mirror.c. */
static bool search_root_fixture_index(cbm_store_t *store, const char *project) {
    static const char *const files[] = {"main.c", "alias/same.c", "mirror.c",
                                        "link.c", "lib/deep.c",   "lib/sym.c"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        const char *base = strrchr(files[i], '/');
        base = base ? base + 1 : files[i];
        char qualified_name[CBM_SZ_256];
        snprintf(qualified_name, sizeof(qualified_name), "%s.%s", project, files[i]);
        cbm_node_t file = {.project = project,
                           .label = "File",
                           .name = base,
                           .qualified_name = qualified_name,
                           .file_path = files[i]};
        if (cbm_store_upsert_node(store, &file) <= 0) {
            return false;
        }
    }
    cbm_node_t inside = {.project = project,
                         .label = "Variable",
                         .name = "INSIDE_SYMBOL",
                         .qualified_name = "search-root.INSIDE_SYMBOL",
                         .file_path = "main.c",
                         .start_line = 1,
                         .end_line = 1};
    cbm_node_t far_symbol = {.project = project,
                             .label = "Variable",
                             .name = "FAR_DIR_SYMBOL",
                             .qualified_name = "search-root.lib.FAR_DIR_SYMBOL",
                             .file_path = "lib/sym.c",
                             .start_line = 1,
                             .end_line = 1};
    return cbm_store_upsert_node(store, &inside) > 0 &&
           cbm_store_upsert_node(store, &far_symbol) > 0;
}

typedef struct {
    bool ok;               /* a non-error response with text content */
    bool inside_file;      /* main.c reported */
    bool inside_dir_link;  /* alias/same.c reported (directory link inside) */
    bool inside_file_link; /* mirror.c reported (file link inside) */
    bool outside;          /* any line or path from beyond the root */
} search_root_probe_t;

static search_root_probe_t search_root_probe(cbm_mcp_server_t *srv, const char *args) {
    search_root_probe_t probe = {0};
    char *response = cbm_mcp_handle_tool(srv, "search_code", args);
    char *inner = response ? extract_text_content(response) : NULL;
    probe.ok = response && !strstr(response, "\"isError\":true") && inner;
    if (probe.ok) {
        probe.inside_file = strstr(inner, "main.c") != NULL;
        probe.inside_dir_link = strstr(inner, "alias/same.c") != NULL;
        probe.inside_file_link = strstr(inner, "mirror.c") != NULL;
        static const char *const outside_markers[] = {"ROOTCHECK_NEEDLE_FAR", "FAR_DIR_SYMBOL",
                                                      "deep.c", "sym.c", "link.c"};
        for (size_t i = 0; i < sizeof(outside_markers) / sizeof(outside_markers[0]); i++) {
            if (strstr(inner, outside_markers[i])) {
                probe.outside = true;
            }
        }
    }
    free(inner);
    free(response);
    return probe;
}

#define SEARCH_ROOT_ARGS(extra) \
    "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"search-root\"" extra "}"
#endif

/* Scoped route, real scan command: the index lists lib/deep.c and lib/sym.c,
 * lstat follows the lib -> <outside>/dir link and calls both regular, grep
 * reads the targets. Every output mode must leave those lines out while
 * main.c and alias/same.c (a directory link that stays inside) stay in.
 * Fork: the scoped list writer keeps mirror.c and link.c (links as their
 * last path component); mirror.c resolves inside and is kept, link.c
 * resolves outside and is dropped like lib/. */
TEST(search_code_matches_stay_inside_project_root) {
#ifdef _WIN32
    SKIP_PLATFORM("POSIX symbolic-link fixture; see search_root_fixture_create");
#else
    search_root_fixture_t fx;
    bool fixture_ok = search_root_fixture_create(&fx);
    if (!fixture_ok) {
        search_root_fixture_destroy(&fx);
    }
    ASSERT_TRUE(fixture_ok);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "search-root";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, fx.root), CBM_STORE_OK);
    ASSERT_TRUE(search_root_fixture_index(store, project));

    static const char *const args[] = {
        SEARCH_ROOT_ARGS(""),
        SEARCH_ROOT_ARGS(",\"format\":\"json\""),
        SEARCH_ROOT_ARGS(",\"mode\":\"full\""),
        SEARCH_ROOT_ARGS(",\"mode\":\"full\",\"format\":\"json\""),
        SEARCH_ROOT_ARGS(",\"mode\":\"files\""),
        SEARCH_ROOT_ARGS(",\"context\":2"),
        "{\"pattern\":\"ROOTCHECK_NEEDLE_[A-Z]+\",\"project\":\"search-root\",\"regex\":true}",
    };
    enum { PROBES = sizeof(args) / sizeof(args[0]) };
    search_root_probe_t probes[PROBES];
    for (size_t i = 0; i < PROBES; i++) {
        probes[i] = search_root_probe(srv, args[i]);
    }
    /* Dropped files are not counted either: the exact total is the two
     * lines inside the root, as it would be after a fresh index. */
    char *json_response = cbm_mcp_handle_tool(srv, "search_code", args[1]);
    char *json_inner = json_response ? extract_text_content(json_response) : NULL;
    bool total_counts_inside_only = json_inner && strstr(json_inner, "\"total_grep_matches\":3");
    free(json_inner);
    free(json_response);

    cbm_mcp_server_free(srv);
    search_root_fixture_destroy(&fx);

    for (size_t i = 0; i < PROBES; i++) {
        ASSERT_TRUE(probes[i].ok);
        ASSERT_FALSE(probes[i].outside);
        ASSERT_TRUE(probes[i].inside_file);
        ASSERT_TRUE(probes[i].inside_dir_link);
        ASSERT_TRUE(probes[i].inside_file_link);
    }
    ASSERT_TRUE(total_counts_inside_only);
    PASS();
#endif
}


/* search_code compiles path_filter into a regex before it checks pattern,
 * project and the project root. Every one of those early error returns must
 * release the compiled regex. The leak itself is only visible to a leak
 * detector such as LeakSanitizer, so this test drives each return with a valid
 * path_filter and asserts the error taken. */
TEST(search_code_early_errors_release_path_filter_regex) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* No pattern. */
    char *resp = cbm_mcp_handle_tool(
        srv, "search_code", "{\"project\":\"nonexistent\",\"path_filter\":\"^cbm_leak_probe/\"}");
    bool pattern_error = resp && strstr(resp, "pattern is required") != NULL;
    free(resp);

    /* No project. */
    resp = cbm_mcp_handle_tool(srv, "search_code",
                               "{\"pattern\":\"main\",\"path_filter\":\"^cbm_leak_probe/\"}");
    bool project_error = resp && strstr(resp, "project is required") != NULL;
    free(resp);

    /* Unknown project, with a file_pattern alongside the path filter. */
    resp = cbm_mcp_handle_tool(srv, "search_code",
                               "{\"pattern\":\"main\",\"project\":\"nonexistent\","
                               "\"file_pattern\":\"*.c\",\"path_filter\":\"^cbm_leak_probe/\"}");
    bool root_error = resp && strstr(resp, "project not found or not indexed") != NULL;
    free(resp);

    cbm_mcp_server_free(srv);
    ASSERT_TRUE(pattern_error);
    ASSERT_TRUE(project_error);
    ASSERT_TRUE(root_error);
    PASS();
}

/* ── C-macro namespace (PR C1) ────────────────────────────────── */

/* A C macro's QN ends in "#macro", which no caller spells. get_code_snippet
 * still returns the macro for its short name, for a dotted suffix and for the
 * QN it had before the fence (`<module>.<NAME>`); when a definition owns that
 * QN or that name, the definition is the answer. */
TEST(snippet_c_macro_namespace_c1) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);

    cbm_node_t only_macro = {.project = "test-project",
                             .label = "Macro",
                             .name = "MAX_LEN",
                             .qualified_name = "test-project.lib.cfg.MAX_LEN#macro",
                             .file_path = "main.go",
                             .start_line = 7,
                             .end_line = 8};
    cbm_node_t type = {.project = "test-project",
                       .label = "Type",
                       .name = "state_t",
                       .qualified_name = "test-project.lib.xx.state_t",
                       .file_path = "main.go",
                       .start_line = 3,
                       .end_line = 3};
    cbm_node_t shadowed_macro = {.project = "test-project",
                                 .label = "Macro",
                                 .name = "state_t",
                                 .qualified_name = "test-project.lib.xx.state_t#macro",
                                 .file_path = "main.go",
                                 .start_line = 11,
                                 .end_line = 12};
    ASSERT_GT(cbm_store_upsert_node(st, &only_macro), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &type), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &shadowed_macro), 0);

    static const char *const macro_inputs[] = {
        "{\"qualified_name\":\"MAX_LEN\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"cfg.MAX_LEN\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"test-project.lib.cfg.MAX_LEN\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"test-project.lib.cfg.MAX_LEN#macro\",\"project\":\"test-project\"}"};
    for (size_t i = 0; i < sizeof(macro_inputs) / sizeof(macro_inputs[0]); i++) {
        char *resp = call_snippet(srv, macro_inputs[i]);
        ASSERT_NOT_NULL(resp);
        if (!strstr(resp, "\"qualified_name\":\"test-project.lib.cfg.MAX_LEN#macro\"")) {
            fprintf(stderr, "  [c1-snippet] %s -> %.300s\n", macro_inputs[i], resp);
        }
        ASSERT_NOT_NULL(strstr(resp, "\"qualified_name\":\"test-project.lib.cfg.MAX_LEN#macro\""));
        ASSERT_NOT_NULL(strstr(resp, "\"label\":\"Macro\""));
        free(resp);
    }

    static const char *const definition_inputs[] = {
        "{\"qualified_name\":\"test-project.lib.xx.state_t\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"xx.state_t\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"state_t\",\"project\":\"test-project\"}"};
    for (size_t i = 0; i < sizeof(definition_inputs) / sizeof(definition_inputs[0]); i++) {
        char *resp = call_snippet(srv, definition_inputs[i]);
        ASSERT_NOT_NULL(resp);
        if (!strstr(resp, "\"label\":\"Type\"")) {
            fprintf(stderr, "  [c1-snippet] %s -> %.300s\n", definition_inputs[i], resp);
        }
        ASSERT_NOT_NULL(strstr(resp, "\"qualified_name\":\"test-project.lib.xx.state_t\""));
        ASSERT_NOT_NULL(strstr(resp, "\"label\":\"Type\""));
        free(resp);
    }

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}


/* trace_path hides and marks tests by the rule TESTS edges use (upstream
 * 2cceb3f19, 6e3d8c296). The substring rule it replaces dropped every caller in
 * a file such as latest_news.py ("test_") and kept Java's *Test and Ruby's
 * *_spec callers. */
TEST(tool_trace_path_uses_the_shared_test_rule) {
    static const struct {
        const char *path;
        const char *properties;
        bool is_test;
    } cases[] = {
        {"news/latest_news.py", "{}", false},
        {"src/contest_rules.py", "{}", false},
        {"fastapi/testclient.py", "{}", false},
        {"e2e/login.spec.ts", "{}", true},
        {"src/FooTest.java", "{}", true},
        {"src/PodSpec.java", "{}", false},
        {"lib/user_spec.rb", "{}", true},
        {"Tests/Suite/run.cpp", "{}", true},
        {"polls/tests.py", "{}", true},
        {"src/inline.rs", "{\"is_test\":true}", true},
        {"src/plain.rs", "{\"is_test\":false}", false},
        {"src/nested.rs", "{\"nested\":{\"is_test\":true}}", false},
    };
    const int count = (int)(sizeof(cases) / sizeof(cases[0]));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, "trace-kinds");
    cbm_store_upsert_project(st, "trace-kinds", "/tmp/trace-kinds");
    cbm_node_t hub = {.project = "trace-kinds",
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "trace-kinds.hub",
                      .file_path = "src/hub.py"};
    int64_t hub_id = cbm_store_upsert_node(st, &hub);
    ASSERT_GT(hub_id, 0);
    for (int i = 0; i < count; i++) {
        char name[32];
        char qn[64];
        snprintf(name, sizeof(name), "case_%02d", i);
        snprintf(qn, sizeof(qn), "trace-kinds.%s", name);
        cbm_node_t n = {.project = "trace-kinds",
                        .label = "Function",
                        .name = name,
                        .qualified_name = qn,
                        .file_path = cases[i].path,
                        .properties_json = cases[i].properties};
        int64_t id = cbm_store_upsert_node(st, &n);
        ASSERT_GT(id, 0);
        cbm_edge_t e = {
            .project = "trace-kinds", .source_id = id, .target_id = hub_id, .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(st, &e), 0);
    }
    for (int with_tests = 0; with_tests < 2; with_tests++) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"trace-kinds\",\"function_name\":\"hub\","
                 "\"direction\":\"inbound\",\"depth\":1,\"include_tests\":%s}",
                 with_tests ? "true" : "false");
        char *resp = cbm_mcp_handle_tool(srv, "trace_path", args);
        ASSERT_NOT_NULL(resp);
        char *inner = extract_text_content(resp);
        free(resp);
        yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *callers = yyjson_obj_get(yyjson_doc_get_root(doc), "callers");
        yyjson_val *edges = yyjson_obj_get(yyjson_doc_get_root(doc), "caller_edges");
        for (int i = 0; i < count; i++) {
            char name[32];
            snprintf(name, sizeof(name), "case_%02d", i);
            yyjson_val *row = NULL;
            size_t idx = 0;
            size_t max = 0;
            yyjson_val *it = NULL;
            yyjson_arr_foreach(callers, idx, max, it) {
                if (strcmp(yyjson_get_str(yyjson_obj_get(it, "name")), name) == 0) {
                    row = it;
                }
            }
            bool want = with_tests || !cases[i].is_test;
            if ((row != NULL) != want) {
                fprintf(stderr, "  %s: listed=%d\n", cases[i].path, row != NULL);
            }
            ASSERT_EQ(row != NULL, want);
            if (row) {
                ASSERT_EQ(yyjson_is_true(yyjson_obj_get(row, "is_test")), cases[i].is_test);
            }
        }
        ASSERT_EQ(yyjson_arr_size(edges), yyjson_arr_size(callers));
        yyjson_doc_free(doc);
        free(inner);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

/* Names of one trace list with their hops, "a:1 b:2", sorted. */
static std::string trace_names(cbm_mcp_server_t *srv, const char *function, const char *direction,
                               const char *mode, const char *parameter, std::string *note) {
    char args[512];
    snprintf(args, sizeof(args),
             "{\"project\":\"flow\",\"function_name\":\"%s\",\"direction\":\"%s\","
             "\"mode\":\"%s\",\"parameter_name\":\"%s\"}",
             function, direction, mode, parameter);
    char *resp = cbm_mcp_handle_tool(srv, "trace_path", args);
    char *inner = resp ? extract_text_content(resp) : NULL;
    free(resp);
    yyjson_doc *doc = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool in = strcmp(direction, "inbound") == 0;
    std::vector<std::string> names;
    size_t idx = 0;
    size_t max = 0;
    yyjson_val *row = NULL;
    yyjson_arr_foreach(yyjson_obj_get(root, in ? "callers" : "callees"), idx, max, row) {
        const char *name = yyjson_get_str(yyjson_obj_get(row, "name"));
        names.push_back(std::string(name ? name : "?") + ":" +
                        std::to_string(yyjson_get_int(yyjson_obj_get(row, "hop"))));
    }
    std::sort(names.begin(), names.end());
    std::string out;
    for (const std::string &name : names) {
        out += (out.empty() ? "" : " ") + name;
    }
    if (note) {
        const char *key = in ? "callers_parameter_note" : "callees_parameter_note";
        const char *text = yyjson_get_str(yyjson_obj_get(root, key));
        const char *ignored = yyjson_get_str(yyjson_obj_get(root, "parameter_note"));
        *note = text ? text : (ignored ? ignored : "");
    }
    yyjson_doc_free(doc);
    free(inner);
    return out;
}

/* Upstream 0f9cc015, 2c064f04, 0f3991bd: trace_path advertised parameter_name,
 * parsed it and dropped it, so every caller came back whatever was asked. */
TEST(tool_trace_path_follows_one_parameter) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, "flow");
    cbm_store_upsert_project(st, "flow", "/tmp/flow");
    const struct {
        const char *name, *label, *file, *signature;
    } nodes[] = {
        {"fetch", "Function", "app.py", "(url, token=None, *, retries: int = 3, **extra)"},
        {"both", "Function", "app.py", "(u, t)"},
        {"by_keyword", "Function", "app.py", "(t)"},
        {"outer", "Function", "app.py", "(v)"},
        {"literal", "Function", "app.py", "()"},
        {"calls_literal", "Function", "app.py", "(x)"},
        {"sink", "Function", "app.py", "(s_token, s_url)"},
        {"many", "Function", "app.py", "(u, w)"},
        {"send", "Method", "app.py", "(\\n    self, body, *rest\\n)"},
        {"m_caller", "Function", "app.py", "(c, b)"},
        {"goSend", "Function", "a.go", "(ctx context.Context, path, host string, opts ...Opt)"},
        {"goCaller", "Function", "a.go", "(h string, o Opt)"},
        {"cWrite", "Function", "a.cpp",
         "(const std::map<int, char> &rows, char buf[16], int (*n)[2], long len = f(1, 2))"},
        {"cCaller", "Function", "a.cpp", "(char *data, long size)"},
        {"spread_to", "Function", "app.py", "(url, token=None, *, retries=3)"},
        {"spreads", "Function", "app.py", "(*args, **kwargs)"},
        {"spreads_rest", "Function", "app.py", "(first, *args)"},
        {"into_spreads", "Function", "app.py", "(p)"},
        {"deref_to", "Function", "a.cpp", "(int a, int b)"},
        {"deref", "Function", "a.cpp", "(int *q)"},
    };
    const int count = (int)(sizeof(nodes) / sizeof(nodes[0]));
    int64_t ids[count];
    for (int i = 0; i < count; i++) {
        std::string qn = std::string("flow.") + nodes[i].name;
        std::string props = std::string("{\"signature\":\"") + nodes[i].signature + "\"}";
        cbm_node_t n = {.project = "flow",
                        .label = nodes[i].label,
                        .name = nodes[i].name,
                        .qualified_name = qn.c_str(),
                        .file_path = nodes[i].file,
                        .properties_json = props.c_str()};
        ids[i] = cbm_store_upsert_node(st, &n);
        ASSERT_GT(ids[i], 0);
    }
    const struct {
        const char *from, *to, *args, *more;
    } edges[] = {
        {"both", "fetch", "{'i':0,'e':'u'},{'i':1,'e':'t'}", ""},
        {"by_keyword", "fetch", "{'i':0,'k':'token','e':'t'}", ""},
        {"outer", "by_keyword", "{'i':0,'e':'v'}", ""},
        {"literal", "fetch", "{'i':0,'k':'token','e':'5'},{'i':1,'k':'retries','e':'9'},"
                             "{'i':2,'k':'undeclared','e':'1'}", ""},
        {"calls_literal", "literal", "{'i':0,'e':'x'}", ""},
        {"many", "fetch", "{'i':0,'e':'u'}", ",'call_lines':[3,9]"},
        {"fetch", "sink", "{'i':0,'e':'token'},{'i':1,'e':'url.lower()'}", ""},
        {"m_caller", "send", "{'i':0,'e':'c'},{'i':1,'e':'b'},{'i':2,'e':'b'}", ""},
        {"goCaller", "goSend", "{'i':0,'e':'nil'},{'i':1,'e':'h'},{'i':2,'e':'h'},"
                               "{'i':3,'e':'o'},{'i':4,'e':'o'}", ""},
        {"cCaller", "cWrite", "{'i':0,'e':'m'},{'i':1,'e':'data'},{'i':2,'e':'0'},"
                              "{'i':3,'e':'size'}", ""},
        {"spreads", "spread_to", "{'i':0,'e':'*args'},{'i':1,'e':'**kwargs'}", ""},
        {"spreads_rest", "spread_to", "{'i':0,'e':'first'},{'i':1,'e':'*args'}", ""},
        {"into_spreads", "spreads", "{'i':0,'e':'p'}", ""},
        {"deref", "deref_to", "{'i':0,'e':'*q'},{'i':1,'e':'0'}", ""},
    };
    for (const auto &edge : edges) {
        int64_t from = 0;
        int64_t to = 0;
        for (int i = 0; i < count; i++) {
            from = strcmp(nodes[i].name, edge.from) == 0 ? ids[i] : from;
            to = strcmp(nodes[i].name, edge.to) == 0 ? ids[i] : to;
        }
        std::string props =
            std::string("{'line':3,'args':[") + edge.args + "]" + edge.more + "}";
        std::replace(props.begin(), props.end(), '\'', '"');
        cbm_edge_t e = {.project = "flow",
                        .source_id = from,
                        .target_id = to,
                        .type = "CALLS",
                        .properties_json = props.c_str()};
        ASSERT_GT(cbm_store_insert_edge(st, &e), 0);
    }
    const struct {
        const char *function, *direction, *parameter, *want;
    } cases[] = {
        /* a keyword argument is matched by name, not by its position */
        {"fetch", "inbound", "url", "both:1 many:1"},
        {"fetch", "inbound", "token", "both:1 by_keyword:1 literal:1 outer:2"},
        {"fetch", "inbound", "retries", "literal:1"},
        {"fetch", "inbound", "extra", "literal:1"},
        /* url.lower() is a new value */
        {"fetch", "outbound", "token", "sink:1"},
        {"fetch", "outbound", "url", ""},
        {"both", "outbound", "t", "fetch:1 sink:2"},
        /* a method's receiver is not an argument; *rest takes all that follow */
        {"send", "inbound", "body", "m_caller:1"},
        {"send", "inbound", "rest", "m_caller:1"},
        {"m_caller", "outbound", "c", "send:1"},
        {"goSend", "inbound", "host", "goCaller:1"},
        {"goCaller", "outbound", "o", "goSend:1"},
        {"cWrite", "inbound", "buf", "cCaller:1"},
        {"cCaller", "outbound", "size", "cWrite:1"},
        {"fetch", "inbound", "nosuch", ""},
        /* *args and **kwargs may fill any parameter that no other argument
         * fills; *args no keyword-only one */
        {"spread_to", "inbound", "url", "into_spreads:2 spreads:1 spreads_rest:1"},
        {"spread_to", "inbound", "token", "into_spreads:2 spreads:1 spreads_rest:1"},
        {"spread_to", "inbound", "retries", "spreads:1"},
        {"spreads", "outbound", "args", "spread_to:1"},
        {"into_spreads", "outbound", "p", "spread_to:2 spreads:1"},
        /* in C++ a leading * is no spread */
        {"deref_to", "inbound", "b", "deref:1"},
        {"deref_to", "inbound", "a", "deref:1"},
        {"deref", "outbound", "q", "deref_to:1"},
    };
    for (const auto &c : cases) {
        std::string got =
            trace_names(srv, c.function, c.direction, "data_flow", c.parameter, NULL);
        ASSERT_STR_EQ(got.c_str(), c.want);
    }
    std::string note;
    trace_names(srv, "fetch", "inbound", "data_flow", "nosuch", &note);
    ASSERT_NOT_NULL(strstr(note.c_str(), "No parameter 'nosuch'"));
    ASSERT_NOT_NULL(strstr(note.c_str(), "url, token=None, retries: int = 3, **extra"));
    trace_names(srv, "fetch", "inbound", "data_flow", "token", &note);
    ASSERT_NOT_NULL(strstr(note.c_str(), " 1 more could not be ruled out"));
    ASSERT_NULL(strstr(note.c_str(), "may pass it"));
    trace_names(srv, "spread_to", "inbound", "data_flow", "token", &note);
    ASSERT_NOT_NULL(strstr(note.c_str(), " 3 of them may pass it"));
    trace_names(srv, "spread_to", "inbound", "data_flow", "url", &note);
    ASSERT_NOT_NULL(strstr(note.c_str(), " 2 of them may pass it"));
    /* outside data_flow mode it has no meaning, and the answer says so */
    std::string all = trace_names(srv, "fetch", "inbound", "calls", "url", &note);
    ASSERT_STR_EQ(all.c_str(), "both:1 by_keyword:1 calls_literal:2 literal:1 many:1 outer:2");
    ASSERT_NOT_NULL(strstr(note.c_str(), "ignored"));
    cbm_mcp_server_free(srv);
    PASS();
}

SUITE(mcp) {
    RUN_TEST(autoindex_limit_guards_non_git_root_issue713);
    RUN_TEST(autoindex_limit_admits_under_limit_issue713);
    RUN_TEST(index_restart_cap_reads_env_strictly);
#ifndef _WIN32
    RUN_TEST(mcp_destructive_symlink_paths_preserve_backing_database);
#endif
    RUN_TEST(mcp_delete_busy_preserves_explicit_target);
    RUN_TEST(mcp_corrupt_quarantine_busy_preserves_generation);
    RUN_TEST(mcp_index_name_of_another_root_is_refused_issue1578);
    RUN_TEST(mcp_index_derived_name_collision_keeps_both_projects);
    RUN_TEST(mcp_index_derived_name_collision_reverse_order);
    RUN_TEST(mcp_index_derived_name_of_missing_owner_is_kept);
    RUN_TEST(mcp_index_repository_honors_non_ascii_allowed_root);
    RUN_TEST(mcp_locked_database_is_an_incomplete_lookup);

    /* JSON-RPC parsing */
    RUN_TEST(jsonrpc_parse_request);
    RUN_TEST(jsonrpc_parse_notification);
    RUN_TEST(jsonrpc_parse_invalid);
    RUN_TEST(jsonrpc_parse_tools_call);
    RUN_TEST(jsonrpc_parse_string_id_issue253);
    RUN_TEST(jsonrpc_format_response_string_id_issue253);

    /* JSON-RPC parsing — edge cases */
    RUN_TEST(jsonrpc_parse_empty_string);
    RUN_TEST(jsonrpc_parse_missing_jsonrpc_field);
    RUN_TEST(jsonrpc_parse_missing_method);
    RUN_TEST(jsonrpc_parse_string_id);
    RUN_TEST(jsonrpc_parse_no_params);
    RUN_TEST(jsonrpc_parse_extra_whitespace);
    RUN_TEST(jsonrpc_parse_array_not_object);

    /* JSON-RPC formatting */
    RUN_TEST(jsonrpc_format_response);
    RUN_TEST(jsonrpc_format_error);

    /* MCP protocol helpers */
    RUN_TEST(mcp_initialize_response);
    RUN_TEST(mcp_tools_list);
    RUN_TEST(mcp_tools_array_schemas_have_items);
    RUN_TEST(mcp_text_result);
    RUN_TEST(mcp_text_result_error);
    RUN_TEST(mcp_text_result_object_payload_carries_structured_content);
    RUN_TEST(mcp_text_result_text_payload_omits_structured_content);
    RUN_TEST(mcp_text_result_error_carries_structured_error);
    RUN_TEST(mcp_tools_list_declares_no_output_schema);
    RUN_TEST(mcp_tool_result_validation_rejects_partial_response);
    RUN_TEST(mcp_tool_deadlines_are_bounded_and_tool_specific);
    RUN_TEST(mcp_tool_worker_name_rejects_option_injection);
    RUN_TEST(mcp_update_check_can_be_disabled);

    /* Argument extraction */
    RUN_TEST(mcp_get_tool_name);
    RUN_TEST(mcp_get_arguments);
    RUN_TEST(mcp_get_string_arg);
    RUN_TEST(mcp_get_int_arg);
    RUN_TEST(mcp_get_bool_arg);

    /* Argument extraction — edge cases */
    RUN_TEST(mcp_get_string_arg_empty_json);
    RUN_TEST(mcp_get_string_arg_empty_object);
    RUN_TEST(mcp_get_string_arg_nested_value);
    RUN_TEST(mcp_get_string_arg_int_value);
    RUN_TEST(mcp_get_int_arg_empty_json);
    RUN_TEST(mcp_get_int_arg_string_value);
    RUN_TEST(mcp_get_int_arg_bool_value);
    RUN_TEST(mcp_get_bool_arg_empty_json);
    RUN_TEST(mcp_get_bool_arg_int_value);
    RUN_TEST(mcp_get_tool_name_empty_json);
    RUN_TEST(mcp_get_tool_name_missing_name);
    RUN_TEST(mcp_get_arguments_empty_json);
    RUN_TEST(mcp_get_arguments_no_arguments_key);

    /* Server protocol handling */
    RUN_TEST(server_handle_initialize);
    RUN_TEST(server_handle_initialized_notification);
    RUN_TEST(server_handle_tools_list);
    RUN_TEST(server_handle_unknown_method);
    RUN_TEST(server_handle_discover_probe_logs_info);

    /* Server handle — edge cases */
    RUN_TEST(server_handle_invalid_json);
    RUN_TEST(server_handle_empty_object);
    RUN_TEST(server_handle_tools_call_missing_name);

    /* Tool handlers */
    RUN_TEST(tool_list_projects_empty);
    RUN_TEST(tool_list_projects_includes_a_project_with_a_miss_graph);
    RUN_TEST(tool_trace_totals_respect_test_filter_tests_root_subtree_issue1294);
    RUN_TEST(search_code_full_preserves_utf8_source);
#if defined(CBM_ENABLE_TEST_SEAMS) && !defined(_WIN32)
    RUN_TEST(search_code_skips_files_past_the_scan_cap);
#endif
    RUN_TEST(search_graph_semantic_only_skips_structural_scan);
    RUN_TEST(index_response_reports_persisted_coverage_on_reindex);
    RUN_TEST(index_response_reports_parse_unusable_range_end_issue963);
    RUN_TEST(index_long_log_override_writes_no_cut_path);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(index_response_reports_walk_coverage);
#endif
    RUN_TEST(tool_list_projects_pages_deterministically);
    RUN_TEST(search_code_oversized_path_filter_is_tool_error);
    RUN_TEST(search_graph_oversized_name_pattern_is_tool_error);
    RUN_TEST(search_code_file_pattern_prefilter_boundaries);
    RUN_TEST(search_code_windows_prefilter_precedes_content_scan);
    RUN_TEST(search_code_grep_cmd_reports_truncation);
    RUN_TEST(tool_get_graph_schema_empty);
    RUN_TEST(tool_unknown_tool);
    RUN_TEST(tool_search_graph_basic);
    RUN_TEST(tool_get_architecture_cycles_detects_scc);
    RUN_TEST(tool_get_code_snippet_clips_whole_file_node);
    RUN_TEST(tool_get_code_snippet_withholds_source_whose_content_drifted_issue2585);
    RUN_TEST(tool_inspect_symbol_withholds_source_whose_content_drifted_issue2585);
    RUN_TEST(tool_search_graph_includes_node_properties);
    RUN_TEST(tool_search_graph_caps_long_docstrings);
    RUN_TEST(tool_search_graph_caps_long_signatures);
    RUN_TEST(tool_query_graph_basic);
    RUN_TEST(tool_index_status_no_project);
    RUN_TEST(tool_index_status_includes_git_metadata);
    RUN_TEST(tool_index_status_reports_an_unreadable_count_as_an_error);

    /* Tool handlers with validation */
    RUN_TEST(tool_trace_call_path_not_found);
    RUN_TEST(tool_trace_missing_function_name);
    RUN_TEST(tool_delete_project_not_found);
    RUN_TEST(tool_get_architecture_empty);
    RUN_TEST(tool_get_architecture_emits_populated_sections);
    RUN_TEST(tool_query_graph_missing_query);

    /* Pipeline-dependent tool handlers */
    RUN_TEST(tool_index_repository_missing_path);
    RUN_TEST(tool_get_code_snippet_missing_qn);
    RUN_TEST(tool_get_code_snippet_not_found);
    RUN_TEST(tool_get_code_snippet_reads_a_whole_file);
    RUN_TEST(tool_search_code_missing_pattern);
    RUN_TEST(tool_search_code_no_project);
    RUN_TEST(search_code_multi_word);
    RUN_TEST(search_code_literal_pipe_warns_issue282);
    RUN_TEST(search_code_ampersand_accepted_issue272);
    RUN_TEST(search_code_tab_separated_words);
    RUN_TEST(search_code_root_path_is_shell_literal_issue3151);
    RUN_TEST(detect_changes_does_not_rewrite_git_index_issue3466);
    RUN_TEST(tool_detect_changes_no_project);
    RUN_TEST(detect_changes_node_in_hunks_overlap_issue1363);
    RUN_TEST(detect_changes_seeds_only_touched_symbol_issue1363);
    RUN_TEST(detect_changes_zero_overlap_falls_back_issue1363);
    RUN_TEST(detect_changes_subdirectory_project_translates_git_root_paths_issue1951);
    RUN_TEST(detect_changes_default_base_follows_origin_head_issue1357);
    RUN_TEST(detect_changes_default_base_falls_back_to_master_issue1357);
    RUN_TEST(detect_changes_explicit_base_is_used_as_given_issue1357);
    RUN_TEST(detect_changes_unresolvable_default_names_tried_ref_issue1357);
    RUN_TEST(detect_changes_refuses_a_truncated_git_command);
    RUN_TEST(tool_underscore_projects_visible_in_cache_scans);
    RUN_TEST(index_supervisor_clean_exit_without_response_is_named_failure_issue1300);
    RUN_TEST(tool_manage_adr_no_project);
    RUN_TEST(tool_manage_adr_get_with_existing_adr);
    RUN_TEST(tool_manage_adr_unified_backend_issue256);
    RUN_TEST(tool_ingest_traces_basic);
    RUN_TEST(tool_ingest_traces_empty);

    /* Idle store eviction */
    RUN_TEST(store_idle_eviction);
    RUN_TEST(store_idle_no_eviction_within_timeout);
    RUN_TEST(store_idle_evict_protects_initial_store);
    RUN_TEST(store_idle_evict_access_resets_timer);

    /* URI helpers */
    RUN_TEST(parse_file_uri_unix);
    RUN_TEST(parse_file_uri_windows);
    RUN_TEST(parse_file_uri_invalid);

    /* URI helpers — edge cases */
    RUN_TEST(parse_file_uri_http_scheme);
    RUN_TEST(parse_file_uri_ftp_scheme);
    RUN_TEST(parse_file_uri_buffer_too_small);
    RUN_TEST(parse_file_uri_spaces_in_path);
    RUN_TEST(parse_file_uri_null_out_path);
    RUN_TEST(parse_file_uri_zero_size);

    /* Poll/getline FILE* buffering fix */
#ifndef _WIN32
    RUN_TEST(mcp_server_run_rapid_messages);
#endif

    /* Snippet resolution (port of snippet_test.go) */
    RUN_TEST(snippet_exact_qn);
    RUN_TEST(snippet_qn_suffix);
    RUN_TEST(snippet_unique_short_name);
    RUN_TEST(snippet_name_tier);
    RUN_TEST(snippet_ambiguous_short_name);
    RUN_TEST(snippet_not_found);
    RUN_TEST(snippet_fuzzy_suggestions);
    RUN_TEST(snippet_enriched_properties);
    RUN_TEST(snippet_fuzzy_last_segment);
    RUN_TEST(snippet_auto_resolve_default);
    RUN_TEST(snippet_auto_resolve_enabled);
    RUN_TEST(snippet_include_neighbors_default);
    RUN_TEST(snippet_include_neighbors_enabled);
    RUN_TEST(tool_bad_project_name_no_overflow_issue235);
#ifndef _WIN32
    RUN_TEST(tool_unknown_project_skips_nonregular_cache_db);
#endif
    RUN_TEST(tool_index_repository_cross_repo_rejects_non_string_targets);
    RUN_TEST(cross_repo_never_creates_missing_target);
    RUN_TEST(tool_index_repository_resolves_root_path_from_project_name_issue1211);
    RUN_TEST(index_format_stale_db_rebuilds_once_issue769);
    RUN_TEST(index_recovery_quarantines_exit_nonzero);
    RUN_TEST(index_recovery_systemic_exit_nonzero_gives_up);
    RUN_TEST(tool_index_repository_unknown_project_name_still_requires_repo_path);
    RUN_TEST(tools_list_is_one_page);
    RUN_TEST(tool_trace_path_current_source_and_budget);
    RUN_TEST(tool_trace_between_preserves_identity_and_filters);
    RUN_TEST(tool_trace_between_rejects_ambiguous_and_invalid_entries);
    RUN_TEST(tool_trace_direct_strict_hashes_current_path_and_withholds_source);
    RUN_TEST(tool_trace_direct_strict_rejects_restored_metadata_content_change);
    RUN_TEST(tool_trace_direct_unknown_deleted_outside_and_index_only);
    RUN_TEST(tool_trace_direct_strict_rejects_metadata_and_file_budget);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(tool_trace_direct_strict_rejects_aggregate_hash_budget);
#endif
    RUN_TEST(tool_trace_path_carries_location_and_call_site);
    RUN_TEST(tool_trace_path_test_filter_is_case_insensitive);
    RUN_TEST(tool_trace_test_nodes_do_not_spend_result_budget);
    RUN_TEST(store_bfs_result_and_examined_caps_are_truthful);
    RUN_TEST(store_bfs_null_filter_still_enforces_examined_cap);
    RUN_TEST(tool_inspect_symbol_uses_graph_declarations);
    RUN_TEST(tool_inspect_overload_family_labels_scope_and_declarations);
    RUN_TEST(tool_inspect_symbol_declarations_page_with_budget);
    RUN_TEST(tool_inspect_symbol_header_only_equivalent_declarations);
    RUN_TEST(tool_inspect_symbol_scoped_declaration_finds_callers);
    RUN_TEST(tool_inspect_symbol_unions_calls_to_declaration_and_definition);
    RUN_TEST(tool_inspect_symbol_caller_file_pages_are_complete);
    RUN_TEST(tool_inspect_symbol_metadata_and_errors_obey_byte_budget);
    RUN_TEST(tool_inspect_symbol_one_call);
    RUN_TEST(tool_inspect_symbol_reports_bounded_distinct_call_lines);
    RUN_TEST(tool_inspect_symbol_accepts_scoped_name);
    RUN_TEST(tool_symbol_lookup_accepts_a_path_without_the_namespace);
    RUN_TEST(tool_inspect_symbol_ambiguous_returns_suggestions);
    RUN_TEST(tool_trace_path_python_class_includes_own_init_callers);
    RUN_TEST(tool_trace_path_constructor_bridge_scope);
    RUN_TEST(tool_trace_path_possible_callees_stay_apart_from_calls);
    RUN_TEST(tool_trace_path_possible_callees_follow_the_hierarchy);
    RUN_TEST(tool_trace_path_possible_callees_filter_tests_and_non_callables);
    RUN_TEST(tool_trace_path_possible_callees_only_for_dispatching_calls);
    RUN_TEST(tool_trace_path_possible_callees_yield_first_under_budget);
    RUN_TEST(tool_inspect_symbol_python_class_includes_own_init_callers);
    RUN_TEST(tool_inspect_symbol_constructor_bridge_scope);
    RUN_TEST(tool_search_code_max_bytes_truncates_with_continuation);
    RUN_TEST(tool_project_resolves_from_cwd);
#ifndef _WIN32
    RUN_TEST(session_in_subdirectory_uses_indexed_ancestor);
    RUN_TEST(delete_path_arg_does_not_scope_later_calls);
#endif
    RUN_TEST(tool_call_ends_reads_on_cached_store);
    RUN_TEST(hook_edit_impact_note);
    /* #518/#519 — BM25 prose search */
    RUN_TEST(bm25_finds_section_by_its_prose_issue518);
    RUN_TEST(bm25_finds_module_by_promoted_description_issue519);
    RUN_TEST(bm25_results_and_total_stay_consistent_issue518);
    RUN_TEST(bm25_identifier_match_outranks_prose_only_match_issue518);
    RUN_TEST(bm25_applies_label_filter);
    RUN_TEST(tool_search_graph_empty_semantic_query_is_ignored);
    RUN_TEST(tool_semantic_query_uses_the_words_of_the_index);
    RUN_TEST(tool_semantic_query_order_is_stable);
    RUN_TEST(tool_semantic_query_tests_do_not_crowd_out_code);
    RUN_TEST(tool_semantic_query_says_when_it_cannot_search);
    RUN_TEST(bm25_serves_unranked_labels_when_named);
    RUN_TEST(bm25_zero_hint_names_the_label);
    RUN_TEST(bm25_ranks_exact_name_first);
    RUN_TEST(bm25_exact_name_survives_the_inner_limit);
    RUN_TEST(bm25_label_filter_survives_the_inner_limit);
    RUN_TEST(bm25_case_insensitive_exact_name_survives_the_inner_limit);
    RUN_TEST(bm25_label_and_path_filter_survive_the_inner_limit);
    RUN_TEST(bm25_searches_legacy_four_column_fts_without_error_issue518);
    RUN_TEST(tool_trace_call_path_qn_fallback_frees_name_miss);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(search_code_scan_in_process_writes_grep_records);
    RUN_TEST(search_code_scan_in_process_binary_and_crlf);
    RUN_TEST(search_code_scan_in_process_limits_globs_and_literals);
    RUN_TEST(search_code_scan_in_process_threads_keep_list_order);
    RUN_TEST(search_code_scan_in_process_caps_long_records);
    RUN_TEST(search_code_scan_in_process_utf8_quantifier_prefilter);
#endif
    RUN_TEST(search_code_context_window_is_bounded);
    RUN_TEST(search_code_context_extreme_values_answer_normally);
    RUN_TEST(search_code_rejects_quote_in_file_pattern);
    RUN_TEST(search_code_file_pattern_matches_repo_relative_path_issue2836);
    RUN_TEST(search_code_matches_stay_inside_project_root);
    RUN_TEST(search_code_early_errors_release_path_filter_regex);
    RUN_TEST(tool_trace_path_definition_beats_c_macro_c1);
    RUN_TEST(snippet_c_macro_namespace_c1);
    RUN_TEST(tool_trace_path_uses_the_shared_test_rule);
    RUN_TEST(tool_trace_path_follows_one_parameter);
}
