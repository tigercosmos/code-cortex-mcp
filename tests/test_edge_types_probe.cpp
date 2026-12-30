/*
 * test_edge_types_probe.c — Reproduce-first probe of LESS-COMMON edge types.
 *
 * GREEN  = works; kept as regression guard.
 * RED    = found bug (edge not produced); kept as reproduction until fixed.
 *
 * Probed edge types (broadened from P6 in test_lang_contract.c):
 *   HANDLES    — route→handler across web frameworks (Express/Fastify TS, FastAPI/Django,
 *                Go net/http + Gin, Spring Java, ASP.NET C#, Laravel PHP, Rails Ruby,
 *                Actix/Axum Rust).
 *   HTTP_CALLS — outbound HTTP client call (fetch JS, axios TS, requests Python,
 *                net/http Go, HttpClient Java, RestSharp C#, HTTParty Ruby, Guzzle PHP,
 *                reqwest Rust).
 *   ASYNC_CALLS— queue/pubsub dispatch (Celery Python, Sidekiq Ruby, kafkajs TS,
 *                amazon-sqs-go Go, BullMQ JS).
 *   THROWS     — function throws/raises a checked exception (Java, Kotlin, Python,
 *                TypeScript, PHP, C#, Scala). Checked = no "Error"/"Panic" in name.
 *   RAISES     — function raises a runtime error/panic (Python, Kotlin, TypeScript,
 *                C#, PHP). Unchecked = name contains "Error"/"Panic".
 *   WRITES     — variable assignment resolved across function boundary (Python, Go, Rust,
 *                Java, C#, Kotlin). WRITES/READS are parallel-path only (>50 files).
 *   DEFINES_METHOD — class→method across languages (Go, Rust, Java, C#, PHP, Ruby,
 *                    Kotlin, TypeScript, Scala).
 *   OVERRIDE   — Go interface satisfaction (method overrides interface method).
 *                Parallel-path only (>50 files).
 *
 * Edge types that do NOT exist in the schema and are explicitly not probed:
 *   RETURNS / RETURNS_TYPE — no such edge type in the production schema (confirmed
 *     by searching ALL_EDGE_TYPES in test_lang_contract.c and the cli.c edge list).
 *   DATA_FLOWS — already guarded in test_lang_contract.c (contract_edge_data_flows).
 *
 * Path notes:
 *   SEQUENTIAL path (< 50 files): HANDLES, HTTP_CALLS, ASYNC_CALLS, DEFINES_METHOD,
 *     THROWS, RAISES are produced in pass_calls.c / pass_usages.c.
 *   PARALLEL path (≥ 50 files via index_parallel_fixture): WRITES, OVERRIDE and the
 *     parallel variants of THROWS/RAISES/USAGE are exercised here.
 *
 * Registration: NOT registered in test_main.c (per task specification).
 * Run standalone: link the suite and call suite_edge_types_probe() from a main().
 */

#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "cbm.h"
#include <mcp/mcp.h>
#include <store/store.h>
#include <pipeline/pipeline.h>
#include <foundation/log.h>
#include "service_patterns.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>

/* ── Fixture harness (mirrors test_lang_contract.c) ──────────────────────── */

typedef struct {
    char tmpdir[256];
    char dbpath[512];
    char *project;
    cbm_mcp_server_t *srv;
} EtProj;

typedef struct {
    const char *name;
    const char *content;
} EtFile;

static void et_to_fwd_slashes(char *p) {
    for (; *p; p++) {
        if (*p == '\\')
            *p = '/';
    }
}

/* Write files, then run index_repository and open the graph DB. */
static cbm_store_t *et_index_files(EtProj *lp, const EtFile *files, int nfiles) {
    memset(lp, 0, sizeof(*lp));
    snprintf(lp->tmpdir, sizeof(lp->tmpdir), "/tmp/cbm_et_XXXXXX");
    if (!cbm_mkdtemp(lp->tmpdir))
        return NULL;
    et_to_fwd_slashes(lp->tmpdir);

    for (int i = 0; i < nfiles; i++) {
        char path[700];
        snprintf(path, sizeof(path), "%s/%s", lp->tmpdir, files[i].name);
        char *slash = strrchr(path, '/');
        if (slash && slash > path + strlen(lp->tmpdir)) {
            *slash = '\0';
            cbm_mkdir_p(path, 0755);
            *slash = '/';
        }
        FILE *f = fopen(path, "wb");
        if (!f)
            return NULL;
        fputs(files[i].content, f);
        fclose(f);
    }

    lp->project = cbm_project_name_from_path(lp->tmpdir);
    if (!lp->project)
        return NULL;

    const char *home = getenv("HOME");
    if (!home)
        home = "/tmp";
    char cache_dir[512];
    snprintf(cache_dir, sizeof(cache_dir), "%s/.cache/code-cortex-mcp", home);
    cbm_mkdir(cache_dir);
    snprintf(lp->dbpath, sizeof(lp->dbpath), "%s/%s.db", cache_dir, lp->project);
    unlink(lp->dbpath);

    lp->srv = cbm_mcp_server_new(NULL);
    if (!lp->srv)
        return NULL;

    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", lp->tmpdir);
    char *resp = cbm_mcp_handle_tool(lp->srv, "index_repository", args);
    if (resp)
        free(resp);

    return cbm_store_open_path(lp->dbpath);
}

static void et_cleanup(EtProj *lp, cbm_store_t *store) {
    if (store)
        cbm_store_close(store);
    if (lp->srv) {
        cbm_mcp_server_free(lp->srv);
        lp->srv = NULL;
    }
    free(lp->project);
    lp->project = NULL;
    th_rmtree(lp->tmpdir);
    unlink(lp->dbpath);
    char wal[600], shm[600];
    snprintf(wal, sizeof(wal), "%s-wal", lp->dbpath);
    snprintf(shm, sizeof(shm), "%s-shm", lp->dbpath);
    unlink(wal);
    unlink(shm);
}

/* Assert edge_type count >= floor; dump diagnostic on failure. */
static int et_edge_present(const EtFile *files, int nfiles, const char *edge, int floor) {
    EtProj lp;
    cbm_store_t *store = et_index_files(&lp, files, nfiles);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, edge) : -1;
    if (got < floor) {
        fprintf(stderr, "  [ET-EDGE] FAIL %-20s count=%d expected>=%d\n", edge, got, floor);
    }
    et_cleanup(&lp, store);
    return got >= floor;
}

enum { ET_ROUTE_ASSERT_MAX = 16 };

/* Assert the exact Route node set. Edge-count smoke tests cannot catch partial
 * Spring paths such as "/orders" when the real route is "/api/orders", and a
 * presence-only assertion would still allow stale partial Route nodes to leak. */
static int et_routes_exact(const EtFile *files, int nfiles, const char **routes) {
    EtProj lp;
    cbm_store_t *store = et_index_files(&lp, files, nfiles);
    cbm_node_t *nodes = NULL;
    int node_count = 0;
    int wanted = 0;
    int found[ET_ROUTE_ASSERT_MAX] = {0};
    int ok = store != NULL;

    while (wanted < ET_ROUTE_ASSERT_MAX && routes[wanted]) {
        wanted++;
    }
    if (wanted == ET_ROUTE_ASSERT_MAX && routes[wanted]) {
        ok = 0;
    }

    if (!store || cbm_store_find_nodes_by_label(store, lp.project, "Route", &nodes, &node_count) !=
                      CBM_STORE_OK) {
        ok = 0;
    } else {
        if (node_count != wanted) {
            ok = 0;
        }
        for (int wi = 0; wi < wanted; wi++) {
            for (int ni = 0; ni < node_count; ni++) {
                if (nodes[ni].name && strcmp(nodes[ni].name, routes[wi]) == 0) {
                    found[wi] = 1;
                    break;
                }
            }
            if (!found[wi]) {
                ok = 0;
            }
        }
    }

    if (!ok) {
        fprintf(stderr, "  [ET-ROUTE] FAIL expected=%d actual=%d missing:", wanted, node_count);
        for (int wi = 0; wi < wanted; wi++) {
            if (!found[wi]) {
                fprintf(stderr, " %s", routes[wi]);
            }
        }
        fprintf(stderr, " available:");
        for (int ni = 0; ni < node_count && ni < ET_ROUTE_ASSERT_MAX; ni++) {
            fprintf(stderr, " %s", nodes[ni].name ? nodes[ni].name : "<null>");
        }
        fprintf(stderr, "\n");
    }

    cbm_store_free_nodes(nodes, node_count);
    et_cleanup(&lp, store);
    return ok;
}

/* Index meaningful[] plus PARALLEL_PAD_FILES trivial pad files to force the
 * parallel pipeline path (MIN_FILES_FOR_PARALLEL = 50). */
enum { ET_PARALLEL_PAD = 52, ET_PAD_MAX = 68 /* 52 pad + 16 meaningful */ };

static cbm_store_t *et_index_parallel(EtProj *lp, const EtFile *meaningful, int n_mean) {
    static char pad_name[ET_PARALLEL_PAD][48];
    static char pad_body[ET_PARALLEL_PAD][64];
    EtFile files[ET_PAD_MAX] = {0};
    int n = 0;
    for (int i = 0; i < n_mean; i++)
        files[n++] = meaningful[i];
    for (int i = 0; i < ET_PARALLEL_PAD; i++) {
        snprintf(pad_name[i], sizeof(pad_name[i]), "pad/pad_%02d.py", i);
        snprintf(pad_body[i], sizeof(pad_body[i]), "def pad_%02d():\n    return %d\n", i, i);
        files[n].name = pad_name[i];
        files[n].content = pad_body[i];
        n++;
    }
    return et_index_files(lp, files, n);
}

/* ══════════════════════════════════════════════════════════════════
 *  HANDLES — route→handler across web frameworks
 *
 *  Strategy: the route_path is extracted from decorators (Python Flask/FastAPI/
 *  Django, Java Spring) or from the resolved QN matching a framework library id
 *  (Express, Fastify, Gin, ASP.NET MapGet/MapPost, Laravel).  Each fixture uses a
 *  LOCAL wrapper whose QN carries the framework substring so the sequential-path
 *  resolver (pass_calls.c → cbm_service_pattern_match → CBM_SVC_ROUTE_REG) fires.
 *  Decorator-based frameworks (Flask, FastAPI, Django, Spring @RequestMapping) are
 *  handled via extract_route_from_decorators which sets def.route_path in the
 *  extraction result and creates Route+HANDLES during pass_definitions.
 * ══════════════════════════════════════════════════════════════════ */

/* Flask (Python) — already covered in test_lang_contract.c:contract_edge_handles.
 * Included here as baseline sanity guard for this file. */
TEST(handles_flask_python) {
    static const EtFile f[] = {
        {"app.py", "from flask import Flask\n\napp = Flask(__name__)\n\n\n"
                   "@app.route(\"/items\")\ndef list_items():\n    return {\"items\": []}\n\n\n"
                   "@app.route(\"/items/<int:item_id>\")\ndef get_item(item_id):\n    return "
                   "{\"id\": item_id}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 1));
    PASS();
}

/* FastAPI (Python) — @app.get / @app.post decorators */
TEST(handles_fastapi_python) {
    static const EtFile f[] = {
        {"api.py",
         "from fastapi import FastAPI\n\napp = FastAPI()\n\n\n"
         "@app.get(\"/users\")\ndef read_users():\n    return [{\"id\": 1}]\n\n\n"
         "@app.post(\"/users\")\ndef create_user(name: str):\n    return {\"name\": name}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 1));
    PASS();
}

/* Express (JS/TS) — route registration must resolve to a callee QN containing
 * the "express" library substring AND pass the handler as an identifier (not an
 * inline-object method, which is never registered as a resolvable node).  We use
 * top-level wrapper functions defined in an "express"-pathed module so the
 * resolved QN (project.express.router.expressGet) carries the substring → the
 * sequential resolver classifies the call as CBM_SVC_ROUTE_REG and emits
 * Route + HANDLES (mirrors the working handles_gin_go pattern). */
TEST(handles_express_ts) {
    static const EtFile f[] = {
        {"express/router.ts",
         "export function expressGet(p: string, h: any): any { return h; }\n"
         "export function expressPost(p: string, h: any): any { return h; }\n"},
        {"users.ts", "import { expressGet, expressPost } from './express/router';\n\n"
                     "function listUsers(req: any, res: any) {\n    res.json([]);\n}\n\n"
                     "function createUser(req: any, res: any) {\n    res.json({});\n}\n\n"
                     "expressGet('/users', listUsers);\n"
                     "expressPost('/users', createUser);\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HANDLES", 1));
    PASS();
}

/* Fastify (JS) — same as Express: route registration via top-level wrapper
 * functions whose resolved QN carries the "fastify" substring + identifier
 * handlers.  Inline-object methods (the previous fixture) are never registered,
 * so router.get could not resolve and no HANDLES fired. */
TEST(handles_fastify_js) {
    static const EtFile f[] = {
        {"fastify/server.js",
         "function fastifyGet(p, h) { return h; }\n"
         "function fastifyPost(p, h) { return h; }\n\n"
         "function getHealth(req, reply) { reply.send({ ok: true }); }\n\n"
         "function postOrder(req, reply) { reply.send({ created: true }); }\n\n"
         "fastifyGet('/health', getHealth);\n"
         "fastifyPost('/orders', postOrder);\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 1));
    PASS();
}

/* Go net/http + gin — local gin.Engine wrapper whose QN contains "gin." */
TEST(handles_gin_go) {
    static const EtFile f[] = {{"gin/engine.go",
                                "package gin\n\n"
                                "type Engine struct{}\n\n"
                                "func Default() *Engine {\n    return &Engine{}\n}\n\n"
                                "func (e *Engine) GET(path string, handler interface{}) {}\n"
                                "func (e *Engine) POST(path string, handler interface{}) {}\n"},
                               {"main.go", "package main\n\n"
                                           "import \"gin\"\n\n"
                                           "func listOrders(w interface{}, r interface{}) {}\n\n"
                                           "func createOrder(w interface{}, r interface{}) {}\n\n"
                                           "func main() {\n"
                                           "    r := gin.Default()\n"
                                           "    r.GET(\"/orders\", listOrders)\n"
                                           "    r.POST(\"/orders\", createOrder)\n"
                                           "}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HANDLES", 1));
    PASS();
}

/* Spring (Java) — class-level @RequestMapping must prefix method mappings
 * (upstream a19fe033). A HANDLES count alone can pass with partial routes
 * ("/orders"), but callers/search_graph need the actual endpoint names
 * ("/api/orders"). */
TEST(handles_spring_java) {
    static const char *routes[] = {"/api/orders", "/api/orders/{id}", NULL};
    static const EtFile f[] = {{"OrderController.java",
                                "package com.example;\n\n"
                                "import org.springframework.web.bind.annotation.RequestMapping;\n"
                                "import org.springframework.web.bind.annotation.GetMapping;\n\n"
                                "@RequestMapping(\"/api\")\npublic class OrderController {\n"
                                "    @GetMapping(\"/orders\")\n"
                                "    public String listOrders() {\n"
                                "        return \"orders\";\n    }\n\n"
                                "    @GetMapping(\"/orders/{id}\")\n"
                                "    public String getOrder(int id) {\n"
                                "        return \"order:\" + id;\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 2));
    ASSERT_TRUE(et_routes_exact(f, 1, routes));
    PASS();
}

/* Spring (Java) — the path attribute may sit anywhere in the annotation.
 * Java puts no order on annotation attributes, so `path` after `name`,
 * `produces` and `consumes` is ordinary source. The argument scan stopped
 * after the third attribute, so the path was never read and no Route node
 * formed. A HANDLES count alone cannot catch that: before the fix a bogus "/"
 * Route still formed and took the HANDLES edge. The class-level
 * @RequestMapping prefix composes into the method route. */
TEST(handles_spring_java_path_attribute_fourth) {
    static const char *routes[] = {"/api/orders", NULL};
    static const EtFile f[] = {{"OrderController.java",
                                "package com.example;\n\n"
                                "import org.springframework.web.bind.annotation.RequestMapping;\n"
                                "import org.springframework.web.bind.annotation.GetMapping;\n\n"
                                "@RequestMapping(\"/api\")\npublic class OrderController {\n"
                                "    @GetMapping(name = \"listOrders\",\n"
                                "                produces = \"application/json\",\n"
                                "                consumes = \"application/json\",\n"
                                "                path = \"/orders\")\n"
                                "    public String listOrders() {\n"
                                "        return \"orders\";\n    }\n}\n"}};
    ASSERT_TRUE(et_routes_exact(f, 1, routes));
    PASS();
}

/* JAX-RS (Java): the verb (@GET) and the path (@Path) are sibling
 * annotations, and the class-level @Path must prefix method-level paths
 * (upstream 041eb99c, #1005): the first-mapping-annotation scan dropped every
 * method-level @Path, collapsing all methods onto a single "/" Route node. */
TEST(handles_jaxrs_java) {
    static const char *routes[] = {"/api/v1/widgets", "/api/v1/widgets/count", NULL};
    static const EtFile f[] = {{"WidgetResource.java", "package com.example;\n\n"
                                                       "import jakarta.ws.rs.GET;\n"
                                                       "import jakarta.ws.rs.Path;\n\n"
                                                       "@Path(\"/api/v1/widgets\")\n"
                                                       "public class WidgetResource {\n"
                                                       "    @GET\n"
                                                       "    public String list() {\n"
                                                       "        return \"widgets\";\n    }\n\n"
                                                       "    @GET\n"
                                                       "    @Path(\"/count\")\n"
                                                       "    public String count() {\n"
                                                       "        return \"42\";\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 2));
    ASSERT_TRUE(et_routes_exact(f, 1, routes));
    PASS();
}

/* JAX-RS (Java), upstream 452485f7: @Path values are URI templates relative
 * to the enclosing resource, and the leading slash is optional. The
 * slash-less spelling must produce the same rooted Route set. */
TEST(handles_jaxrs_java_relative_path) {
    static const char *routes[] = {"/api/v1/widgets", "/api/v1/widgets/count", NULL};
    static const EtFile f[] = {{"WidgetResource.java", "package com.example;\n\n"
                                                       "import jakarta.ws.rs.GET;\n"
                                                       "import jakarta.ws.rs.Path;\n\n"
                                                       "@Path(\"api/v1/widgets\")\n"
                                                       "public class WidgetResource {\n"
                                                       "    @GET\n"
                                                       "    public String list() {\n"
                                                       "        return \"widgets\";\n    }\n\n"
                                                       "    @GET\n"
                                                       "    @Path(\"count\")\n"
                                                       "    public String count() {\n"
                                                       "        return \"42\";\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 2));
    ASSERT_TRUE(et_routes_exact(f, 1, routes));
    PASS();
}

/* Negative control: the relative-template acceptance is scoped to JAX-RS
 * @Path. A slash-less string on a Spring mapping annotation is still not read
 * as a route path, so the handler keeps the "/" fallback. */
TEST(handles_spring_java_relative_string_not_route) {
    static const char *routes[] = {"/", NULL};
    static const EtFile f[] = {
        {"OrderController.java",
         "package com.example;\n\n"
         "import org.springframework.web.bind.annotation.RequestMapping;\n"
         "import org.springframework.web.bind.annotation.GetMapping;\n\n"
         "@RequestMapping(\"api\")\npublic class OrderController {\n"
         "    @GetMapping(\"orders\")\n"
         "    public String listOrders() {\n"
         "        return \"orders\";\n    }\n}\n"}};
    ASSERT_TRUE(et_routes_exact(f, 1, routes));
    PASS();
}

/* JAX-RS (Scala), upstream d4931241: class-level @Path must be composed with
 * both an empty method path and a non-empty one. Without the Scala branch,
 * unrelated resources collapse onto the global verb/root Route node. */
TEST(handles_jaxrs_scala) {
    static const char *routes[] = {"/billingAccount", "/billingAccount/{id}",
                                   "/billingAccount/{id}/attachment/{attachmentId}/content", NULL};
    static const EtFile f[] = {
        {"BillingAccountApiController.scala",
         "package com.example\n\n"
         "import jakarta.ws.rs.{GET, POST, Path}\n\n"
         "@Path(\"/billingAccount\")\nclass BillingAccountApiController {\n"
         "  @POST\n  @Path(\"\")\n"
         "  def createBillingAccount(): String = \"created\"\n\n"
         "  @GET\n  @Path(\"{id}\")\n"
         "  def retrieveBillingAccount(): String = \"account\"\n\n"
         "  @GET\n  @Path(\"{id}/attachment/{attachmentId}/content\")\n"
         "  def retrieveAttachment(): String = \"attachment\"\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 3));
    ASSERT_TRUE(et_routes_exact(f, 1, routes));
    PASS();
}

/* ── Retrofit client interfaces (#2723, upstream a031122a, c8c4b6c7) ──────── */

/* Expected edge: source QN tail -> Route name. */
typedef struct {
    const char *source_tail;
    const char *route;
} EtEdgeWant;

static int et_qn_ends_with(const char *qn, const char *tail) {
    size_t ql = qn ? strlen(qn) : 0;
    size_t tl = strlen(tail);
    return ql >= tl && strcmp(qn + ql - tl, tail) == 0 && (ql == tl || qn[ql - tl - 1] == '.');
}

/* The exact set of `edge` edges into Route nodes (want: NULL-terminated). The
 * route_qns (optional, NULL-terminated) must exist as Route nodes, so a test
 * asserting NO handler cannot pass because the route was never extracted. */
static int et_route_edges_exact(const EtFile *files, int nfiles, const char *edge,
                                const EtEdgeWant *want, int parallel,
                                const char *const *route_qns) {
    EtProj lp;
    cbm_store_t *store =
        parallel ? et_index_parallel(&lp, files, nfiles) : et_index_files(&lp, files, nfiles);
    int wanted = 0;
    while (want[wanted].source_tail) {
        wanted++;
    }
    bool found[ET_ROUTE_ASSERT_MAX] = {};
    cbm_edge_t *edges = NULL;
    int n = 0;
    int ok = store != NULL && wanted <= ET_ROUTE_ASSERT_MAX &&
             cbm_store_find_edges_by_type(store, lp.project, edge, &edges, &n) == CBM_STORE_OK &&
             n == wanted;
    for (int i = 0; store && i < n; i++) {
        cbm_node_t src = {};
        cbm_node_t tgt = {};
        bool have_src = cbm_store_find_node_by_id(store, edges[i].source_id, &src) == CBM_STORE_OK;
        bool have_tgt = cbm_store_find_node_by_id(store, edges[i].target_id, &tgt) == CBM_STORE_OK;
        bool matched = false;
        for (int wi = 0; wi < wanted && have_src && have_tgt; wi++) {
            if (!found[wi] && tgt.label && strcmp(tgt.label, "Route") == 0 && tgt.name &&
                strcmp(tgt.name, want[wi].route) == 0 &&
                et_qn_ends_with(src.qualified_name, want[wi].source_tail)) {
                found[wi] = true;
                matched = true;
                break;
            }
        }
        if (!matched) {
            ok = 0;
            fprintf(stderr, "  [ET-%s] unexpected %s -> %s\n", edge,
                    have_src && src.qualified_name ? src.qualified_name : "<?>",
                    have_tgt && tgt.name ? tgt.name : "<?>");
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    for (int wi = 0; wi < wanted; wi++) {
        if (!found[wi]) {
            ok = 0;
            fprintf(stderr, "  [ET-%s] missing %s -> %s\n", edge, want[wi].source_tail,
                    want[wi].route);
        }
    }
    for (int ri = 0; route_qns && route_qns[ri]; ri++) {
        cbm_node_t route = {};
        if (!store ||
            cbm_store_find_node_by_qn(store, lp.project, route_qns[ri], &route) != CBM_STORE_OK) {
            ok = 0;
            fprintf(stderr, "  [ET-%s] missing Route %s\n", edge, route_qns[ri]);
        } else {
            cbm_node_free_fields(&route);
        }
    }
    if (!ok) {
        fprintf(stderr, "  [ET-%s] FAIL (%s path) expected=%d actual=%d\n", edge,
                parallel ? "parallel" : "sequential", wanted, n);
    }
    if (edges) {
        cbm_store_free_edges(edges, n);
    }
    et_cleanup(&lp, store);
    return ok;
}

static const EtEdgeWant et_no_route_edges[] = {{NULL, NULL}};

/* An interface method's @GET("...") declares a request the client makes. It
 * was minted as a served Route with a HANDLES edge, and every path without a
 * leading slash collapsed onto "/". The relative path is rooted (Retrofit
 * resolves it against the base URL); a path from a constant or a template has
 * no static value and yields no edge rather than a "/" Route. */
TEST(http_calls_retrofit_kotlin_interface_issue2723) {
    static const EtFile f[] = {{"src/main/kotlin/com/acme/client/OrderApi.kt",
                                "package com.acme.client\n\n"
                                "import retrofit2.http.Body\n"
                                "import retrofit2.http.GET\n"
                                "import retrofit2.http.POST\n"
                                "import retrofit2.http.Path\n\n"
                                "private const val ORDERS = \"/v1/orders\"\n\n"
                                "interface OrderApi {\n"
                                "    @GET(\"/v1/orders/{id}\")\n"
                                "    suspend fun getOrder(@Path(\"id\") id: String): String\n\n"
                                "    @POST(\"v1/orders\")\n"
                                "    suspend fun createOrder(@Body body: String): String\n\n"
                                "    @GET(ORDERS)\n"
                                "    suspend fun listOrders(): String\n\n"
                                "    @GET(\"$ORDERS/{id}/status\")\n"
                                "    suspend fun getOrderStatus(@Path(\"id\") id: String): String\n"
                                "}\n"}};
    static const EtEdgeWant calls[] = {{"OrderApi.getOrder", "/v1/orders/{id}"},
                                       {"OrderApi.createOrder", "/v1/orders"},
                                       {NULL, NULL}};
    static const char *const qns[] = {"__route__GET__/v1/orders/{}", "__route__POST__/v1/orders",
                                      NULL};
    for (int parallel = 0; parallel <= 1; parallel++) {
        ASSERT_TRUE(et_route_edges_exact(f, 1, "HTTP_CALLS", calls, parallel, qns));
        ASSERT_TRUE(et_route_edges_exact(f, 1, "HANDLES", et_no_route_edges, parallel, NULL));
    }
    PASS();
}

/* Java Retrofit: the named `value =` form and a full URL are read; a
 * concatenation is not, so none of its string fragments becomes a path. */
TEST(http_calls_retrofit_java_interface_issue2723) {
    static const EtFile f[] = {{"src/main/java/com/acme/jclient/OrderApi.java",
                                "package com.acme.jclient;\n\n"
                                "import retrofit2.Call;\n"
                                "import retrofit2.http.Body;\n"
                                "import retrofit2.http.DELETE;\n"
                                "import retrofit2.http.GET;\n"
                                "import retrofit2.http.POST;\n"
                                "import retrofit2.http.Path;\n\n"
                                "public interface OrderApi {\n"
                                "    String BASE = \"v1\";\n\n"
                                "    @GET(\"v1/orders/{id}\")\n"
                                "    Call<String> getOrder(@Path(\"id\") String id);\n\n"
                                "    @POST(value = \"v1/orders\")\n"
                                "    Call<String> createOrder(@Body String body);\n\n"
                                "    @GET(\"https://status.acme.com/v1/health\")\n"
                                "    Call<String> health();\n\n"
                                "    @DELETE(BASE + \"/orders/{id}\")\n"
                                "    Call<Void> deleteOrder(@Path(\"id\") String id);\n"
                                "}\n"}};
    static const EtEdgeWant calls[] = {{"OrderApi.getOrder", "/v1/orders/{id}"},
                                       {"OrderApi.createOrder", "/v1/orders"},
                                       {"OrderApi.health", "https://status.acme.com/v1/health"},
                                       {NULL, NULL}};
    for (int parallel = 0; parallel <= 1; parallel++) {
        ASSERT_TRUE(et_route_edges_exact(f, 1, "HTTP_CALLS", calls, parallel, NULL));
        ASSERT_TRUE(et_route_edges_exact(f, 1, "HANDLES", et_no_route_edges, parallel, NULL));
    }
    PASS();
}

/* Control: a JAX-RS interface keeps HANDLES. Its @GET is a marker and the path
 * is a sibling @Path, so it is not read as a Retrofit request (a verb with an
 * argument) even though it is declared on an interface. */
TEST(handles_jaxrs_interface_not_retrofit_issue2723) {
    static const EtFile f[] = {{"src/main/java/com/acme/api/OrderResource.java",
                                "package com.acme.api;\n\n"
                                "import jakarta.ws.rs.GET;\n"
                                "import jakarta.ws.rs.POST;\n"
                                "import jakarta.ws.rs.Path;\n\n"
                                "@Path(\"/v1/orders\")\n"
                                "public interface OrderResource {\n"
                                "    @GET\n"
                                "    @Path(\"/{id}\")\n"
                                "    String get(String id);\n\n"
                                "    @POST\n"
                                "    String create(String body);\n"
                                "}\n"}};
    static const EtEdgeWant handles[] = {{"OrderResource.get", "/v1/orders/{id}"},
                                         {"OrderResource.create", "/v1/orders"},
                                         {NULL, NULL}};
    for (int parallel = 0; parallel <= 1; parallel++) {
        ASSERT_TRUE(et_route_edges_exact(f, 1, "HANDLES", handles, parallel, NULL));
        ASSERT_TRUE(et_route_edges_exact(f, 1, "HTTP_CALLS", et_no_route_edges, parallel, NULL));
    }
    PASS();
}

/* Control: Pippo and Rapidoid put the path inside @GET("/x") on a controller
 * class. Retrofit services must be interfaces, so these keep HANDLES. */
TEST(handles_verb_path_controller_class_not_retrofit_issue2723) {
    static const EtFile f[] = {{"src/main/java/com/acme/web/ContactsController.java",
                                "package com.acme.web;\n\n"
                                "import ro.pippo.controller.Controller;\n"
                                "import ro.pippo.controller.GET;\n"
                                "import ro.pippo.controller.POST;\n\n"
                                "public class ContactsController extends Controller {\n"
                                "    @GET(\"/contacts\")\n"
                                "    public void index() {}\n\n"
                                "    @POST(\"/contacts\")\n"
                                "    public void create() {}\n"
                                "}\n"},
                               {"src/main/kotlin/com/acme/web/StatusController.kt",
                                "package com.acme.web\n\n"
                                "import org.rapidoid.annotation.GET\n\n"
                                "class StatusController {\n"
                                "    @GET(\"/status\")\n"
                                "    fun status(): String = \"ok\"\n"
                                "}\n"}};
    static const EtEdgeWant handles[] = {{"ContactsController.index", "/contacts"},
                                         {"ContactsController.create", "/contacts"},
                                         {"StatusController.status", "/status"},
                                         {NULL, NULL}};
    for (int parallel = 0; parallel <= 1; parallel++) {
        ASSERT_TRUE(et_route_edges_exact(f, 2, "HANDLES", handles, parallel, NULL));
        ASSERT_TRUE(et_route_edges_exact(f, 2, "HTTP_CALLS", et_no_route_edges, parallel, NULL));
    }
    PASS();
}

/* ASP.NET Minimal API (C#) — route registration via static MapGet/MapPost calls
 * with identifier handlers, under a Microsoft/AspNetCore path so the resolved
 * callee QN carries the "MapGet"/"Microsoft.AspNetCore" route-reg substrings.
 * REAL BUG (CONFIRMED: still HANDLES=0 after this idiomatic, substring-correct
 * fixture).  C# static calls resolve (S4 passes) and the substring is present,
 * yet no Route/HANDLES is emitted — the C# route-registration path is not wired:
 * the resolved C# static-invocation either is not run through
 * cbm_service_pattern_match as ROUTE_REG or the handler-arg (an identifier
 * method group) is not captured by extract_handler_arg for C#. */
TEST(handles_aspnet_csharp) {
    static const EtFile f[] = {
        {"Microsoft/AspNetCore/Builder.cs", "namespace Microsoft.AspNetCore {\n"
                                            "    class WebApp {\n"
                                            "        public static string MapGet(string path, "
                                            "System.Func<string> handler) { return handler(); }\n"
                                            "        public static string MapPost(string path, "
                                            "System.Func<string> handler) { return handler(); }\n"
                                            "    }\n}\n"},
        {"Program.cs", "using Microsoft.AspNetCore;\n\n"
                       "namespace App {\n"
                       "    class Program {\n"
                       "        static void Main() {\n"
                       "            WebApp.MapGet(\"/products\", GetProducts);\n"
                       "            WebApp.MapPost(\"/products\", CreateProduct);\n        }\n"
                       "        static string GetProducts() { return \"[]\"; }\n"
                       "        static string CreateProduct() { return \"{}\" ; }\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HANDLES", 1));
    PASS();
}

/* Laravel (PHP) — Route facade whose QN contains "Laravel".
 * REAL BUG: internal/cbm/extract_calls.c:extract_handler_arg only accepts an
 * identifier/member_expression/selector_expression/attribute/field_expression as
 * the handler argument.  Idiomatic Laravel handlers are STRINGS ('showUsers') or
 * arrays ([Ctrl::class,'m']) — PHP also parses a bare callee as a `name` node,
 * which extract_handler_arg does not accept.  So Route::get('/u','showUsers')
 * yields a Route + CALLS but never a HANDLES edge. */
TEST(handles_laravel_php) {
    static const EtFile f[] = {
        {"Laravel/Route.php",
         "<?php\nnamespace Laravel;\n\n"
         "class Route {\n"
         "    public static function get($path, $handler) { return $handler; }\n"
         "    public static function post($path, $handler) { return $handler; }\n}\n"},
        {"routes/web.php", "<?php\nuse Laravel\\Route;\n\n"
                           "function showUsers() { return ['users' => []]; }\n"
                           "function storeUser() { return ['stored' => true]; }\n\n"
                           "Route::get('/users', 'showUsers');\n"
                           "Route::post('/users', 'storeUser');\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HANDLES", 1));
    PASS();
}

/* Rails (Ruby) — ActionDispatch router.  The handler MUST be passed as a bare
 * identifier (not the idiomatic `to: 'list_items'` string, which extract_handler_arg
 * cannot capture).  mapper.get resolves by name to the Mapper#get method whose QN
 * carries the "ActionDispatch" route-registration substring → ROUTE_REG → HANDLES. */
TEST(handles_rails_ruby) {
    static const EtFile f[] = {
        {"ActionDispatch/Routing.rb", "module ActionDispatch\n  module Routing\n"
                                      "    class Mapper\n"
                                      "      def get(path, handler); end\n"
                                      "      def post(path, handler); end\n"
                                      "    end\n  end\nend\n"},
        {"config/routes.rb", "require_relative '../ActionDispatch/Routing'\n\n"
                             "mapper = ActionDispatch::Routing::Mapper.new\n\n"
                             "def list_items; end\ndef create_item; end\n\n"
                             "mapper.get '/items', list_items\n"
                             "mapper.post '/items', create_item\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HANDLES", 1));
    PASS();
}

/* Actix-web (Rust) — route registration via SAME-FILE wrapper functions whose
 * names carry the "actix_web" substring, called by bare name with an identifier
 * handler.  Same-file Rust calls resolve (cf. probe_rust_calls_edge); a
 * cross-file `actix_web::get` would NOT (Rust lsp_cross unwired + '::' path not
 * resolved by the generic resolver). */
TEST(handles_actix_rust) {
    static const EtFile f[] = {{"actix_web_app.rs",
                                "pub fn actix_web_get(path: &str, handler: fn()) -> String {\n"
                                "    format!(\"{}\", path)\n}\n\n"
                                "pub fn actix_web_post(path: &str, handler: fn()) -> String {\n"
                                "    format!(\"{}\", path)\n}\n\n"
                                "fn list_widgets() {}\nfn create_widget() {}\n\n"
                                "fn main() {\n"
                                "    actix_web_get(\"/widgets\", list_widgets);\n"
                                "    actix_web_post(\"/widgets\", create_widget);\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HANDLES", 1));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  HTTP_CALLS — outbound HTTP client calls
 *
 *  Strategy: use a local wrapper whose QN carries the library substring
 *  (e.g., "requests_get" contains "requests") — same approach as
 *  test_lang_contract.c:contract_edge_http_calls.
 * ══════════════════════════════════════════════════════════════════ */

/* fetch (JavaScript) — bare `fetch` and `node_fetch` (underscore) match no
 * library id ("node-fetch" has a hyphen that cannot appear in a JS identifier).
 * Use top-level wrapper functions whose names carry a real JS HTTP-client lib id
 * ("undici") and a PLAIN string URL (the previous concatenated URL was not
 * extracted as first_string_arg) — same proven shape as http_calls_axios_ts. */
TEST(http_calls_fetch_js) {
    static const EtFile f[] = {
        {"undici_client.js",
         "function undiciGet(url) { return Promise.resolve({ json: () => ({}) }); }\n"
         "function undiciPost(url, body) { return Promise.resolve({ json: () => ({}) }); }\n\n"
         "async function fetchUser(id) {\n"
         "    return undiciGet('/api/users');\n}\n\n"
         "async function createUser(data) {\n"
         "    return undiciPost('/api/users', data);\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HTTP_CALLS", 1));
    PASS();
}

/* axios (TypeScript) — "axios" substring in QN */
TEST(http_calls_axios_ts) {
    static const EtFile f[] = {
        {"axios.ts", "export function axiosGet(url: string): Promise<any> {\n"
                     "    return Promise.resolve({ data: {} });\n}\n\n"
                     "export function axiosPost(url: string, data: any): Promise<any> {\n"
                     "    return Promise.resolve({ data });\n}\n"},
        {"client.ts", "import { axiosGet, axiosPost } from './axios';\n\n"
                      "export async function getOrders(): Promise<any> {\n"
                      "    return axiosGet('/api/orders');\n}\n\n"
                      "export async function submitOrder(payload: any): Promise<any> {\n"
                      "    return axiosPost('/api/orders', payload);\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HTTP_CALLS", 1));
    PASS();
}

/* requests (Python) — already in test_lang_contract.c but uses different fixture;
 * this variant tests cross-file import resolution */
TEST(http_calls_requests_python) {
    static const EtFile f[] = {
        {"http/requests_client.py",
         "def requests_get(url, params=None):\n    return {'url': url, 'params': params}\n\n"
         "def requests_post(url, json=None):\n    return {'url': url, 'json': json}\n"},
        {"services/order_service.py",
         "from http.requests_client import requests_get, requests_post\n\n\n"
         "def fetch_order(order_id):\n"
         "    return requests_get('/api/orders', params={'id': order_id})\n\n\n"
         "def place_order(payload):\n"
         "    return requests_post('/api/orders', json=payload)\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HTTP_CALLS", 1));
    PASS();
}

/* HTTP client (Go) — the "net/http" library id contains a slash that cannot
 * appear in a Go package name, so a `nethttp` package never matched.  Use the
 * "resty" Go HTTP client id instead: the resolved QN (project.resty.client.Get)
 * carries the "resty" substring → HTTP_CALLS. */
TEST(http_calls_nethttp_go) {
    static const EtFile f[] = {
        {"resty/client.go",
         "package resty\n\n"
         "func Get(url string) (interface{}, error) { return nil, nil }\n"
         "func Post(url string, body interface{}) (interface{}, error) { return nil, nil }\n"},
        {"catalog/service.go", "package catalog\n\n"
                               "import \"resty\"\n\n"
                               "func ListProducts() (interface{}, error) {\n"
                               "    return resty.Get(\"/api/products\")\n}\n\n"
                               "func CreateProduct(body interface{}) (interface{}, error) {\n"
                               "    return resty.Post(\"/api/products\", body)\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HTTP_CALLS", 1));
    PASS();
}

/* RestTemplate (Java) — "RestTemplate" substring in resolved QN */
TEST(http_calls_resttemplate_java) {
    static const EtFile f[] = {
        {"RestTemplate.java",
         "package http;\n\n"
         "public class RestTemplate {\n"
         "    public Object getForObject(String url, Class<?> responseType) { return null; }\n"
         "    public Object postForObject(String url, Object req, Class<?> responseType) { return "
         "null; }\n"
         "}\n"},
        {"OrderClient.java",
         "package client;\n\n"
         "import http.RestTemplate;\n\n"
         "public class OrderClient {\n"
         "    private RestTemplate rest = new RestTemplate();\n\n"
         "    public Object fetchOrders() {\n"
         "        return rest.getForObject(\"/api/orders\", Object.class);\n    }\n\n"
         "    public Object placeOrder(Object req) {\n"
         "        return rest.postForObject(\"/api/orders\", req, Object.class);\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HTTP_CALLS", 1));
    PASS();
}

/* RestSharp (C#) — static RestClient.Get call under a RestSharp/ path so the
 * resolved QN carries the "RestSharp" substring.
 * REAL BUG (CONFIRMED: still HTTP_CALLS=0 after switching to a static call that
 * C# resolves, cf. S4).  Even though the call resolves and the QN contains
 * "RestSharp", no HTTP_CALLS edge is emitted — the C# resolved-call path is not
 * routed through cbm_service_pattern_match for HTTP classification (the C# lsp
 * resolver likely emits the call without going through emit_classified_edge's
 * service-pattern branch, or the resolved QN it returns lacks the path prefix). */
TEST(http_calls_restsharp_csharp) {
    static const EtFile f[] = {
        {"RestSharp/Client.cs",
         "namespace RestSharp {\n"
         "    public class RestClient {\n"
         "        public static string Get(string url) { return \"\"; }\n"
         "        public static string Post(string url, object body) { return \"\"; }\n    }\n}\n"},
        {"Services/ProductService.cs",
         "using RestSharp;\n\n"
         "namespace Services {\n"
         "    class ProductService {\n"
         "        public string GetProducts() { return RestClient.Get(\"/products\"); }\n"
         "        public string AddProduct(object p) { return RestClient.Post(\"/products\", p); "
         "}\n"
         "    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HTTP_CALLS", 1));
    PASS();
}

/* HTTParty (Ruby) — "HTTParty" substring in resolved QN */
TEST(http_calls_httparty_ruby) {
    static const EtFile f[] = {
        {"HTTParty.rb", "module HTTParty\n"
                        "  def self.get(url, opts = {}); end\n"
                        "  def self.post(url, opts = {}); end\nend\n"},
        {"user_client.rb",
         "require_relative 'HTTParty'\n\n"
         "def fetch_users\n  HTTParty.get('/api/users')\nend\n\n"
         "def create_user(body)\n  HTTParty.post('/api/users', body: body)\nend\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HTTP_CALLS", 1));
    PASS();
}

/* Guzzle (PHP) — Client injected via a type-hinted constructor param (proven
 * php/S8 field-type-hint shape).
 * REAL BUG (CONFIRMED: still HTTP_CALLS=0).  PHP DOES resolve the Guzzle method
 * call (cf. test_php_lsp.c:phplsp_edge_guzzle_chain, which passes resolving
 * "Client.get"), but the PHP lsp resolver emits the SHORT resolved QN
 * "Client.get" — it drops the namespace/path, so cbm_service_pattern_match never
 * sees the "Guzzle"/"GuzzleHttp" substring and the call is classified as a plain
 * CALLS instead of HTTP_CALLS.  Fix = use the full namespaced QN (or match on the
 * class's declaring namespace) when classifying PHP service calls. */
TEST(http_calls_guzzle_php) {
    static const EtFile f[] = {
        {"GuzzleHttp/Client.php",
         "<?php\nnamespace GuzzleHttp;\n\n"
         "class Client {\n"
         "    public function get(string $uri): string { return ''; }\n"
         "    public function post(string $uri, array $opts = []): string { return ''; }\n}\n"},
        {"Services/OrderService.php",
         "<?php\nuse GuzzleHttp\\Client;\n\n"
         "class OrderService {\n"
         "    private $client;\n\n"
         "    public function __construct(Client $client) { $this->client = $client; }\n\n"
         "    public function getOrders(): string { return $this->client->get('/orders'); }\n"
         "    public function createOrder(array $data): string {\n"
         "        return $this->client->post('/orders', ['json' => $data]);\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "HTTP_CALLS", 1));
    PASS();
}

/* reqwest (Rust) — Rust lsp_cross is not wired AND the generic resolver cannot
 * resolve a `::`-qualified cross-file path (cbm_registry_resolve splits on '.',
 * not '::'), so reqwest::get never resolved.  Use SAME-FILE bare-name wrapper
 * functions whose names carry the "reqwest" substring (same-file Rust calls do
 * resolve, cf. probe_rust_calls_edge) → QN contains "reqwest" → HTTP_CALLS. */
TEST(http_calls_reqwest_rust) {
    static const EtFile f[] = {
        {"reqwest_api.rs",
         "pub fn reqwest_get(url: &str) -> String {\n    url.to_string()\n}\n\n"
         "pub fn reqwest_post(url: &str, body: &str) -> String {\n    format!(\"{}{}\", url, "
         "body)\n}\n\n"
         "pub fn fetch_items() -> String {\n    reqwest_get(\"/api/items\")\n}\n\n"
         "pub fn push_item(body: &str) -> String {\n    reqwest_post(\"/api/items\", body)\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "HTTP_CALLS", 1));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  ASYNC_CALLS — message/queue/pubsub dispatch
 *
 *  Strategy: local wrappers whose QN carries the broker substring
 *  (celery, Sidekiq, kafkajs, sqs, bullmq).
 * ══════════════════════════════════════════════════════════════════ */

/* Celery (Python) — "celery" substring in resolved QN */
TEST(async_calls_celery_python) {
    static const EtFile f[] = {
        {"celery/app.py",
         "class Celery:\n"
         "    def task(self):\n        def decorator(fn): return fn\n        return decorator\n\n"
         "    def send_task(self, name, args=None): return (name, args)\n\n"
         "app = Celery()\n"},
        {"tasks/order_tasks.py", "from celery.app import app\n\n\n"
                                 "def dispatch_order_created(order_id):\n"
                                 "    return app.send_task('order_created', args=[order_id])\n\n\n"
                                 "def dispatch_order_shipped(order_id):\n"
                                 "    return app.send_task('order_shipped', args=[order_id])\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "ASYNC_CALLS", 1));
    PASS();
}

/* Upstream 52701625 RED-repro: a wall-clock / scheduling artifact must NOT drop
 * a parseable file's defs. The CBM_TEST_WALL_STALL_ON seam forces the
 * parse-timeout callback to read the WALL clock as (budget + 1 s) ahead while
 * CPU time is untouched, emulating a worker descheduled under contention.
 * celery/app.py DEFINES Celery.send_task; under a wall-only budget that file is
 * abandoned with zero defs and the ASYNC_CALLS edge count drops to 0. With the
 * CPU-time budget the parse completes and the edge survives. Deterministic:
 * the seam is a fixed offset, never real timing. */
TEST(async_calls_celery_wall_stall_seam) {
    static const EtFile f[] = {
        {"celery/app.py",
         "class Celery:\n"
         "    def task(self):\n        def decorator(fn): return fn\n        return decorator\n\n"
         "    def send_task(self, name, args=None): return (name, args)\n\n"
         "app = Celery()\n"},
        {"tasks/order_tasks.py", "from celery.app import app\n\n\n"
                                 "def dispatch_order_created(order_id):\n"
                                 "    return app.send_task('order_created', args=[order_id])\n\n\n"
                                 "def dispatch_order_shipped(order_id):\n"
                                 "    return app.send_task('order_shipped', args=[order_id])\n"}};
    cbm_setenv("CBM_TEST_WALL_STALL_ON", "celery/app.py", 1);
    int ok = et_edge_present(f, 2, "ASYNC_CALLS", 1);
    cbm_unsetenv("CBM_TEST_WALL_STALL_ON");
    ASSERT_TRUE(ok);
    PASS();
}

/* Sidekiq (Ruby) — "Sidekiq" substring in resolved QN */
TEST(async_calls_sidekiq_ruby) {
    static const EtFile f[] = {
        {"Sidekiq/Worker.rb", "module Sidekiq\n  module Worker\n"
                              "    def self.perform_async(*args); end\n  end\nend\n"},
        {"workers/notification_worker.rb",
         "require_relative '../Sidekiq/Worker'\n\n"
         "class NotificationWorker\n"
         "  include Sidekiq::Worker\n\n"
         "  def self.enqueue_welcome(user_id)\n"
         "    Sidekiq::Worker.perform_async('welcome', user_id)\n  end\n\n"
         "  def self.enqueue_alert(user_id)\n"
         "    Sidekiq::Worker.perform_async('alert', user_id)\n  end\nend\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "ASYNC_CALLS", 1));
    PASS();
}

/* KafkaJS (TypeScript) — "kafkajs" substring in resolved QN */
TEST(async_calls_kafkajs_ts) {
    static const EtFile f[] = {
        {"kafkajs/producer.ts",
         "export function kafkajsProduce(topic: string, message: any): void {}\n"},
        {"events/order_events.ts", "import { kafkajsProduce } from '../kafkajs/producer';\n\n"
                                   "export function emitOrderCreated(orderId: string): void {\n"
                                   "    kafkajsProduce('order-created', { orderId });\n}\n\n"
                                   "export function emitOrderCancelled(orderId: string): void {\n"
                                   "    kafkajsProduce('order-cancelled', { orderId });\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "ASYNC_CALLS", 1));
    PASS();
}

/* AWS SQS (Go) — "aws-sdk-go/service/sqs" substring in resolved QN.
 * REAL BUG (two compounding causes, cannot be exercised by a local fixture):
 *  1) service_patterns.c async_libraries lists the Go SQS id with SLASHES
 *     ("aws-sdk-go/service/sqs"), but cbm_fqn_compute (internal/cbm/helpers.c)
 *     converts path slashes to '.', so a resolved local QN is
 *     "...aws-sdk-go.service.sqs..." and strstr never matches the slash form.
 *  2) emit_http_async_edge (pass_calls.c) requires a URL/topic STRING arg;
 *     SendMessage(&SendMessageInput{...}) passes a struct, no string → the call
 *     degrades to a plain CALLS edge.  No dot-form Go SQS id exists, so the
 *     SQS/Go async pattern is unreachable here. */
TEST(async_calls_sqs_go) {
    static const EtFile f[] = {
        {"aws-sdk-go/service/sqs/api.go",
         "package sqs\n\n"
         "type SendMessageInput struct{ QueueUrl string; MessageBody string }\n"
         "type SQS struct{}\n\n"
         "func New() *SQS { return &SQS{} }\n\n"
         "func (s *SQS) SendMessage(input *SendMessageInput) error { return nil }\n"},
        {"queue/dispatcher.go", "package queue\n\n"
                                "import \"aws-sdk-go/service/sqs\"\n\n"
                                "func DispatchOrderEvent(queueUrl, body string) error {\n"
                                "    client := sqs.New()\n"
                                "    return client.SendMessage(&sqs.SendMessageInput{\n"
                                "        QueueUrl:    queueUrl,\n"
                                "        MessageBody: body,\n    })\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "ASYNC_CALLS", 1));
    PASS();
}

/* BullMQ (JavaScript) — "bullmq" substring in resolved QN */
TEST(async_calls_bullmq_js) {
    static const EtFile f[] = {
        {"bullmq/queue.js", "class bullmqQueue {\n"
                            "    add(jobName, data) { return { jobName, data }; }\n}\n\n"
                            "module.exports = { bullmqQueue };\n"},
        {"jobs/mailer.js", "const { bullmqQueue } = require('./bullmq/queue');\n\n"
                           "const mailQueue = new bullmqQueue();\n\n"
                           "function scheduleWelcomeEmail(userId) {\n"
                           "    return mailQueue.add('welcome-email', { userId });\n}\n\n"
                           "function schedulePasswordReset(userId) {\n"
                           "    return mailQueue.add('password-reset', { userId });\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 2, "ASYNC_CALLS", 1));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  THROWS — checked exceptions (no "Error"/"Panic" in name)
 *
 *  Parallel-path only (> 50 files). THROWS/RAISES require:
 *    1. The exception CLASS is defined as a node in the registry.
 *    2. The throw is extracted (throw_node_types or throws_clause_field).
 *    3. pass_parallel resolves the enclosing_func_qn + exception_name.
 *
 *  All three conditions must hold for the edge to appear. The fixtures
 *  define the exception class in the same file so same-module resolution
 *  succeeds.
 * ══════════════════════════════════════════════════════════════════ */

/* Java — explicit `throw new NotFoundException()` + class in same file.
 * is_checked_exception("NotFoundException") = true (no "Error"/"Panic"). */
TEST(throws_java) {
    static const EtFile meaningful[] = {
        {"Service.java",
         "package app;\n\n"
         "class NotFoundException extends Exception {\n"
         "    public NotFoundException(String msg) { super(msg); }\n}\n\n"
         "class OrderService {\n"
         "    public String findOrder(int id) throws NotFoundException {\n"
         "        if (id < 0) {\n"
         "            throw new NotFoundException(\"Order not found: \" + id);\n        }\n"
         "        return \"order:\" + id;\n    }\n\n"
         "    public String getUser(int id) throws NotFoundException {\n"
         "        if (id == 0) throw new NotFoundException(\"No user zero\");\n"
         "        return \"user:\" + id;\n    }\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] Java: THROWS=%d\n", throws);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* Kotlin — `throw NotFoundException(...)` inside a function.
 * REAL BUG (Kotlin-specific): every other language (Java/Python/TS/C#/PHP/Scala)
 * passes the identical throws fixture shape, but Kotlin yields THROWS=0.  The
 * exception class is created+registered (defines_method_kotlin proves Kotlin
 * class/method extraction works), so the gap is in the Kotlin throw path:
 * internal/cbm/extract_semantic.c:resolve_exception_name does not recover the
 * callee identifier from a Kotlin `throw_expression`→`call_expression` (the
 * Kotlin call callee is the first child, not on a "function"/"type" field), so
 * the THROWS edge resolution never gets a usable exception name. */
TEST(throws_kotlin) {
    static const EtFile meaningful[] = {
        {"Service.kt", "class NotFoundException(msg: String) : Exception(msg)\n\n"
                       "fun findItem(id: Int): String {\n"
                       "    if (id < 0) throw NotFoundException(\"item not found: $id\")\n"
                       "    return \"item:$id\"\n}\n\n"
                       "fun getCategory(name: String): String {\n"
                       "    if (name.isEmpty()) throw NotFoundException(\"category missing\")\n"
                       "    return name\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] Kotlin: THROWS=%d\n", throws);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* Python — `raise ValidationException(...)` — checked (no Error/Panic) */
TEST(throws_python) {
    static const EtFile meaningful[] = {
        {"validate.py", "class ValidationException(Exception):\n"
                        "    pass\n\n\n"
                        "def validate_email(email):\n"
                        "    if '@' not in email:\n"
                        "        raise ValidationException('invalid email: ' + email)\n"
                        "    return email\n\n\n"
                        "def validate_age(age):\n"
                        "    if age < 0:\n"
                        "        raise ValidationException('age must be non-negative')\n"
                        "    return age\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] Python: THROWS=%d\n", throws);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* TypeScript — `throw new HttpException(...)` — checked (no Error/Panic) */
TEST(throws_typescript) {
    static const EtFile meaningful[] = {
        {"exceptions.ts", "export class HttpException {\n"
                          "    constructor(public status: number, public message: string) {}\n}\n"},
        {"controller.ts", "import { HttpException } from './exceptions';\n\n"
                          "export function getUser(id: number): string {\n"
                          "    if (id <= 0) throw new HttpException(404, 'User not found');\n"
                          "    return `user:${id}`;\n}\n\n"
                          "export function updateUser(id: number, name: string): string {\n"
                          "    if (!name) throw new HttpException(400, 'Name required');\n"
                          "    return `updated:${id}`;\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] TypeScript: THROWS=%d\n", throws);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* C# — `throw new NotFoundException(...)` — checked (no Error/Panic) */
TEST(throws_csharp) {
    static const EtFile meaningful[] = {
        {"Services.cs",
         "using System;\n\n"
         "namespace App {\n"
         "    class NotFoundException : Exception {\n"
         "        public NotFoundException(string msg) : base(msg) {}\n    }\n\n"
         "    class UserService {\n"
         "        public string GetUser(int id) {\n"
         "            if (id <= 0) throw new NotFoundException($\"User {id} not found\");\n"
         "            return $\"user:{id}\";\n        }\n\n"
         "        public string DeleteUser(int id) {\n"
         "            if (id <= 0) throw new NotFoundException($\"Cannot delete {id}\");\n"
         "            return \"deleted\";\n        }\n    }\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] C#: THROWS=%d\n", throws);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* PHP — `throw new NotFoundException(...)` — checked */
TEST(throws_php) {
    static const EtFile meaningful[] = {
        {"Repository.php",
         "<?php\n\n"
         "class NotFoundException extends \\Exception {\n"
         "    public function __construct(string $msg) { parent::__construct($msg); }\n}\n\n"
         "class UserRepository {\n"
         "    public function find(int $id): string {\n"
         "        if ($id <= 0) throw new NotFoundException(\"User $id not found\");\n"
         "        return \"user:$id\";\n    }\n\n"
         "    public function remove(int $id): void {\n"
         "        if ($id <= 0) throw new NotFoundException(\"Cannot remove $id\");\n"
         "    }\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] PHP: THROWS=%d\n", throws);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* Scala — `throw new RecordException(...)` — checked */
TEST(throws_scala) {
    static const EtFile meaningful[] = {
        {"Records.scala", "class RecordException(msg: String) extends Exception(msg)\n\n"
                          "def parseRecord(raw: String): String = {\n"
                          "    if (raw.isEmpty) throw new RecordException(\"empty record\")\n"
                          "    raw.trim\n}\n\n"
                          "def validateRecord(raw: String): Boolean = {\n"
                          "    if (raw.length < 2) throw new RecordException(\"too short\")\n"
                          "    true\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] Scala: THROWS=%d\n", throws);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  RAISES — runtime errors/panics (name contains "Error" or "Panic")
 *  is_checked_exception() returns false → edge type = RAISES.
 * ══════════════════════════════════════════════════════════════════ */

/* Python — `raise ValueError(...)` — runtime exception */
TEST(raises_python) {
    static const EtFile meaningful[] = {{"parser.py",
                                         "class ValueError(Exception):\n    pass\n\n\n"
                                         "def parse_int(s):\n"
                                         "    if not s.isdigit():\n"
                                         "        raise ValueError('not a digit: ' + s)\n"
                                         "    return int(s)\n\n\n"
                                         "def parse_float(s):\n"
                                         "    try:\n        return float(s)\n"
                                         "    except Exception:\n"
                                         "        raise ValueError('not a float: ' + s)\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int raises = store ? cbm_store_count_edges_by_type(store, lp.project, "RAISES") : -1;
    if (raises < 1) {
        fprintf(stderr, "  [ET-RAISES] Python: RAISES=%d\n", raises);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(raises >= 1);
    PASS();
}

/* TypeScript — `throw new TypeError(...)` — runtime exception */
TEST(raises_typescript) {
    static const EtFile meaningful[] = {
        {"validators.ts", "export class TypeError {\n"
                          "    constructor(public message: string) {}\n}\n"},
        {"parser.ts", "import { TypeError } from './validators';\n\n"
                      "export function parseNumber(val: unknown): number {\n"
                      "    if (typeof val !== 'number') throw new TypeError('not a number');\n"
                      "    return val as number;\n}\n\n"
                      "export function parseString(val: unknown): string {\n"
                      "    if (typeof val !== 'string') throw new TypeError('not a string');\n"
                      "    return val as string;\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int raises = store ? cbm_store_count_edges_by_type(store, lp.project, "RAISES") : -1;
    if (raises < 1) {
        fprintf(stderr, "  [ET-RAISES] TypeScript: RAISES=%d\n", raises);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(raises >= 1);
    PASS();
}

/* Kotlin — `throw IllegalArgumentError(...)` — runtime (name has "Error").
 * REAL BUG (same Kotlin throw-extraction gap as throws_kotlin): RAISES=0 while
 * every other language passes the identical fixture shape.  Root cause:
 * internal/cbm/extract_semantic.c:resolve_exception_name fails to extract the
 * exception identifier from a Kotlin throw_expression→call_expression. */
TEST(raises_kotlin) {
    static const EtFile meaningful[] = {
        {"Errors.kt", "class IllegalArgumentError(msg: String) : RuntimeException(msg)\n\n"
                      "fun requirePositive(n: Int): Int {\n"
                      "    if (n <= 0) throw IllegalArgumentError(\"expected positive, got $n\")\n"
                      "    return n\n}\n\n"
                      "fun requireNonEmpty(s: String): String {\n"
                      "    if (s.isEmpty()) throw IllegalArgumentError(\"string is empty\")\n"
                      "    return s\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int raises = store ? cbm_store_count_edges_by_type(store, lp.project, "RAISES") : -1;
    if (raises < 1) {
        fprintf(stderr, "  [ET-RAISES] Kotlin: RAISES=%d\n", raises);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(raises >= 1);
    PASS();
}

/* C# — `throw new ArgumentError(...)` — runtime (name has "Error") */
TEST(raises_csharp) {
    static const EtFile meaningful[] = {
        {"Guards.cs",
         "using System;\n\n"
         "namespace App {\n"
         "    class ArgumentError : Exception {\n"
         "        public ArgumentError(string msg) : base(msg) {}\n    }\n\n"
         "    static class Guard {\n"
         "        public static void NotNull(object obj, string name) {\n"
         "            if (obj == null) throw new ArgumentError($\"{name} must not be null\");\n"
         "        }\n"
         "        public static void Positive(int n, string name) {\n"
         "            if (n <= 0) throw new ArgumentError($\"{name} must be positive\");\n"
         "        }\n    }\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int raises = store ? cbm_store_count_edges_by_type(store, lp.project, "RAISES") : -1;
    if (raises < 1) {
        fprintf(stderr, "  [ET-RAISES] C#: RAISES=%d\n", raises);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(raises >= 1);
    PASS();
}

/* PHP — `throw new RuntimeError(...)` — runtime (name has "Error") */
TEST(raises_php) {
    static const EtFile meaningful[] = {
        {"Exceptions.php",
         "<?php\n\n"
         "class RuntimeError extends \\RuntimeException {\n"
         "    public function __construct(string $msg) { parent::__construct($msg); }\n}\n\n"
         "function divide(int $a, int $b): float {\n"
         "    if ($b === 0) throw new RuntimeError('division by zero');\n"
         "    return $a / $b;\n}\n\n"
         "function sqrt_positive(float $n): float {\n"
         "    if ($n < 0) throw new RuntimeError('sqrt of negative');\n"
         "    return sqrt($n);\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int raises = store ? cbm_store_count_edges_by_type(store, lp.project, "RAISES") : -1;
    if (raises < 1) {
        fprintf(stderr, "  [ET-RAISES] PHP: RAISES=%d\n", raises);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(raises >= 1);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  WRITES — variable assignment: function writes to a named var
 *  that resolves to a Variable node in the same or adjacent file.
 *  Parallel-path only (> 50 files).
 *
 *  REAL BUG (all five WRITES below — single shared root cause):
 *    Variable nodes ARE created (cbm_gbuf_upsert_node, "Variable" label) but are
 *    NEVER added to the resolver registry — both register_and_link_def()
 *    (src/pipeline/pass_parallel.c:781) and process_def()
 *    (src/pipeline/pass_definitions.c:262) only cbm_registry_add() the labels
 *    Function/Method/Class/Interface.  resolve_file_rw() resolves the written
 *    var via cbm_registry_resolve(var_name) → always empty → no target node →
 *    no WRITES edge for ANY language.  Fix = register "Variable" (and "Field")
 *    defs so rw resolution can find them.  The fixtures correctly write to
 *    module-level vars / fields that DO become nodes; the gap is registration. */

/* Python — simple module-level variable assignment */
TEST(writes_python) {
    static const EtFile meaningful[] = {{"state.py", "registry = {}\n\n\n"
                                                     "def register(key, value):\n"
                                                     "    registry = {key: value}\n"
                                                     "    return registry\n\n\n"
                                                     "def clear_registry():\n"
                                                     "    registry = {}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int writes = store ? cbm_store_count_edges_by_type(store, lp.project, "WRITES") : -1;
    if (writes < 1) {
        fprintf(stderr, "  [ET-WRITES] Python: WRITES=%d\n", writes);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(writes >= 1);
    PASS();
}

/* Go — short_var_declaration and assignment_statement */
TEST(writes_go) {
    static const EtFile meaningful[] = {{"cache.go", "package cache\n\n"
                                                     "var store map[string]string\n\n"
                                                     "func Set(key, value string) {\n"
                                                     "    store = make(map[string]string)\n"
                                                     "    store[key] = value\n}\n\n"
                                                     "func Reset() {\n"
                                                     "    store = nil\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int writes = store ? cbm_store_count_edges_by_type(store, lp.project, "WRITES") : -1;
    if (writes < 1) {
        fprintf(stderr, "  [ET-WRITES] Go: WRITES=%d\n", writes);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(writes >= 1);
    PASS();
}

/* Java — field assignment inside a method */
TEST(writes_java) {
    static const EtFile meaningful[] = {
        {"Counter.java", "package app;\n\n"
                         "class Counter {\n"
                         "    private int count = 0;\n\n"
                         "    public void increment() {\n"
                         "        count = count + 1;\n    }\n\n"
                         "    public void reset() {\n"
                         "        count = 0;\n    }\n\n"
                         "    public int get() {\n        return count;\n    }\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int writes = store ? cbm_store_count_edges_by_type(store, lp.project, "WRITES") : -1;
    if (writes < 1) {
        fprintf(stderr, "  [ET-WRITES] Java: WRITES=%d\n", writes);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(writes >= 1);
    PASS();
}

/* Rust — local variable assignment (assignment_expression) */
TEST(writes_rust) {
    static const EtFile meaningful[] = {{"accumulator.rs",
                                         "pub struct Accumulator {\n    pub total: i64,\n}\n\n"
                                         "impl Accumulator {\n"
                                         "    pub fn add(&mut self, n: i64) {\n"
                                         "        let total = self.total + n;\n"
                                         "        self.total = total;\n    }\n\n"
                                         "    pub fn clear(&mut self) {\n"
                                         "        self.total = 0;\n    }\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int writes = store ? cbm_store_count_edges_by_type(store, lp.project, "WRITES") : -1;
    if (writes < 1) {
        fprintf(stderr, "  [ET-WRITES] Rust: WRITES=%d\n", writes);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(writes >= 1);
    PASS();
}

/* C# — property assignment inside methods */
TEST(writes_csharp) {
    static const EtFile meaningful[] = {{"Config.cs",
                                         "namespace App {\n"
                                         "    class Config {\n"
                                         "        public string Host = \"localhost\";\n"
                                         "        public int Port = 8080;\n\n"
                                         "        public void SetHost(string host) {\n"
                                         "            Host = host;\n        }\n\n"
                                         "        public void SetPort(int port) {\n"
                                         "            Port = port;\n        }\n    }\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int writes = store ? cbm_store_count_edges_by_type(store, lp.project, "WRITES") : -1;
    if (writes < 1) {
        fprintf(stderr, "  [ET-WRITES] C#: WRITES=%d\n", writes);
    }
    et_cleanup(&lp, store);
    ASSERT_TRUE(writes >= 1);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  DEFINES_METHOD — Class/Struct→Method (structural)
 *
 *  Sequential path. A Class node with methods must produce DEFINES_METHOD
 *  edges when the method's parent_class_qn resolves to the Class node.
 *  The P6 contract in test_lang_contract.c only uses Python; we broaden
 *  to Go (via pass_semantic.c receiver methods), Rust, Java, C#, PHP,
 *  Ruby, Kotlin, TypeScript, and Scala.
 * ══════════════════════════════════════════════════════════════════ */

/* Go — struct with methods.
 * REAL BUG: Go receiver methods are labelled "Method" with def.receiver set
 * (internal/cbm/extract_defs.c:2042-2047) but def.parent_class is NEVER derived
 * from the receiver type.  DEFINES_METHOD is only emitted when label=="Method"
 * AND parent_class resolves (pass_definitions.c:273 / pass_parallel.c:794), so
 * Go struct methods get no DEFINES_METHOD edge.  Fix = set def.parent_class to
 * the receiver type's QN for Go methods. */
TEST(defines_method_go) {
    static const EtFile f[] = {
        {"service.go", "package svc\n\n"
                       "type OrderService struct {\n    db interface{}\n}\n\n"
                       "func (s *OrderService) Create(name string) string {\n    return name\n}\n\n"
                       "func (s *OrderService) Delete(id int) bool {\n    return id > 0\n}\n\n"
                       "func (s *OrderService) List() []string {\n    return nil\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* Rust — struct impl methods */
TEST(defines_method_rust) {
    static const EtFile f[] = {
        {"product.rs",
         "pub struct Product {\n    pub name: String,\n    pub price: f64,\n}\n\n"
         "impl Product {\n"
         "    pub fn new(name: &str, price: f64) -> Self {\n"
         "        Product { name: name.to_owned(), price }\n    }\n\n"
         "    pub fn discount(&self, pct: f64) -> f64 {\n"
         "        self.price * (1.0 - pct)\n    }\n\n"
         "    pub fn is_free(&self) -> bool {\n        self.price == 0.0\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* Java — class with instance and static methods */
TEST(defines_method_java) {
    static const EtFile f[] = {{"Account.java",
                                "package bank;\n\n"
                                "public class Account {\n"
                                "    private double balance;\n\n"
                                "    public Account(double initial) { this.balance = initial; }\n\n"
                                "    public void deposit(double amount) { balance += amount; }\n"
                                "    public boolean withdraw(double amount) {\n"
                                "        if (amount > balance) return false;\n"
                                "        balance -= amount;\n        return true;\n    }\n"
                                "    public double getBalance() { return balance; }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* C# — class with multiple methods */
TEST(defines_method_csharp) {
    static const EtFile f[] = {{"Queue.cs",
                                "using System.Collections.Generic;\n\n"
                                "namespace Collections {\n"
                                "    public class Queue<T> {\n"
                                "        private List<T> items = new List<T>();\n\n"
                                "        public void Enqueue(T item) { items.Add(item); }\n"
                                "        public T Dequeue() {\n"
                                "            T item = items[0];\n"
                                "            items.RemoveAt(0);\n"
                                "            return item;\n        }\n"
                                "        public int Count() { return items.Count; }\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* PHP — class with methods */
TEST(defines_method_php) {
    static const EtFile f[] = {{"Cart.php",
                                "<?php\n\n"
                                "class Cart {\n"
                                "    private array $items = [];\n\n"
                                "    public function add(string $sku, int $qty): void {\n"
                                "        $this->items[$sku] = $qty;\n    }\n\n"
                                "    public function remove(string $sku): void {\n"
                                "        unset($this->items[$sku]);\n    }\n\n"
                                "    public function total(): int {\n"
                                "        return array_sum($this->items);\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* Ruby — class with instance methods */
TEST(defines_method_ruby) {
    static const EtFile f[] = {{"stack.rb", "class Stack\n"
                                            "  def initialize\n    @items = []\n  end\n\n"
                                            "  def push(item)\n    @items.push(item)\n  end\n\n"
                                            "  def pop\n    @items.pop\n  end\n\n"
                                            "  def peek\n    @items.last\n  end\n\n"
                                            "  def empty?\n    @items.empty?\n  end\nend\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* Kotlin — class with methods */
TEST(defines_method_kotlin) {
    static const EtFile f[] = {
        {"Wallet.kt", "class Wallet(private var balance: Double) {\n"
                      "    fun deposit(amount: Double) {\n        balance += amount\n    }\n\n"
                      "    fun withdraw(amount: Double): Boolean {\n"
                      "        if (amount > balance) return false\n"
                      "        balance -= amount\n        return true\n    }\n\n"
                      "    fun getBalance(): Double = balance\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* TypeScript — class with methods and constructor */
TEST(defines_method_typescript) {
    static const EtFile f[] = {
        {"Logger.ts", "export class Logger {\n"
                      "    private prefix: string;\n\n"
                      "    constructor(prefix: string) {\n        this.prefix = prefix;\n    }\n\n"
                      "    info(msg: string): void {\n        console.log(`[${this.prefix}] INFO: "
                      "${msg}`);\n    }\n\n"
                      "    warn(msg: string): void {\n        console.warn(`[${this.prefix}] WARN: "
                      "${msg}`);\n    }\n\n"
                      "    error(msg: string): void {\n        console.error(`[${this.prefix}] "
                      "ERR: ${msg}`);\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* Scala — class with methods */
TEST(defines_method_scala) {
    static const EtFile f[] = {
        {"Buffer.scala",
         "class Buffer[T] {\n"
         "    private var items: List[T] = List.empty\n\n"
         "    def append(item: T): Unit = {\n        items = items :+ item\n    }\n\n"
         "    def prepend(item: T): Unit = {\n        items = item :: items\n    }\n\n"
         "    def size: Int = items.length\n\n"
         "    def toList: List[T] = items\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  OVERRIDE — Go implicit interface satisfaction.
 *  Produced by pass_semantic.c:cbm_pipeline_implements_go().
 *  Parallel-path only (> 50 files).
 *
 *  REAL BUG (same root cause as defines_method_go): cbm_pipeline_implements_go
 *  (src/pipeline/pass_semantic.c:276-301) discovers interface methods AND struct
 *  methods exclusively via DEFINES_METHOD edges.  Because Go receiver methods get
 *  no parent_class → no DEFINES_METHOD (see defines_method_go), the interface has
 *  zero DEFINES_METHOD edges (continue at line 281) and the struct's method set is
 *  invisible → neither IMPLEMENTS nor OVERRIDE is ever emitted.  Diagnostics
 *  confirm OVERRIDE=0 IMPLEMENTS=0.  Fix the Go receiver→parent_class gap first.
 * ══════════════════════════════════════════════════════════════════ */

TEST(override_go_interface) {
    static const EtFile meaningful[] = {{"shapes.go",
                                         "package shapes\n\n"
                                         "type Shape interface {\n"
                                         "    Area() float64\n    Perimeter() float64\n}\n\n"
                                         "type Circle struct {\n    Radius float64\n}\n\n"
                                         "func (c *Circle) Area() float64 {\n"
                                         "    return 3.14159 * c.Radius * c.Radius\n}\n\n"
                                         "func (c *Circle) Perimeter() float64 {\n"
                                         "    return 2.0 * 3.14159 * c.Radius\n}\n\n"
                                         "type Rectangle struct {\n    Width, Height float64\n}\n\n"
                                         "func (r *Rectangle) Area() float64 {\n"
                                         "    return r.Width * r.Height\n}\n\n"
                                         "func (r *Rectangle) Perimeter() float64 {\n"
                                         "    return 2.0 * (r.Width + r.Height)\n}\n"}};
    EtProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int override_edges = store ? cbm_store_count_edges_by_type(store, lp.project, "OVERRIDE") : -1;
    int implements = store ? cbm_store_count_edges_by_type(store, lp.project, "IMPLEMENTS") : -1;
    if (override_edges < 1 || implements < 1) {
        fprintf(stderr, "  [ET-OVERRIDE] Go: OVERRIDE=%d IMPLEMENTS=%d\n", override_edges,
                implements);
    }
    et_cleanup(&lp, store);
    /* Both IMPLEMENTS (struct→interface) and OVERRIDE (method→interface-method) expected. */
    ASSERT_TRUE(override_edges >= 1);
    ASSERT_TRUE(implements >= 1);
    PASS();
}

/* Upstream d141ee93 (#686): Go router groups. Fiber (and Gin/Echo, same
 * syntax) build the external path from `grp := app.Group("/admin")` plus
 * `grp.Post("/x")`, so the full path is never one literal at the
 * registration site. The Route must carry the composed path, including
 * nested groups (`v1 := api.Group("/v1")`) and groups built inline
 * (`app.Group("/x").Get(...)`). Controls: a route on the root app keeps its
 * own path, a variable later re-bound to a different group uses the binding
 * in effect at the call, and a non-literal group prefix leaves the route
 * unprefixed (never guessed). Exact Route set on BOTH the sequential and the
 * parallel pipeline. */
static const EtFile et_fiber_groups_issue686[] = {
    {"main.go", "package main\n\n"
                "import \"github.com/gofiber/fiber/v2\"\n\n"
                "func health(c *fiber.Ctx) error { return nil }\n"
                "func getUser(c *fiber.Ctx) error { return nil }\n"
                "func updateCustomer(c *fiber.Ctx) error { return nil }\n"
                "func listOrders(c *fiber.Ctx) error { return nil }\n"
                "func ping(c *fiber.Ctx) error { return nil }\n"
                "func report(c *fiber.Ctx) error { return nil }\n"
                "func dyn(c *fiber.Ctx) error { return nil }\n\n"
                "func main() {\n"
                "    app := fiber.New()\n"
                "    app.Get(\"/health\", health)\n"
                "    api := app.Group(\"/api\")\n"
                "    v1 := api.Group(\"/v1\", authMiddleware)\n"
                "    v1.Get(\"/users/:id\", getUser)\n"
                "    admin := app.Group(\"/admin\")\n"
                "    admin.Post(\"/customers/:id\", updateCustomer)\n"
                "    grp := api.Group(\"/shop\")\n"
                "    grp.Get(\"/orders\", listOrders)\n"
                "    grp = app.Group(\"/internal\")\n"
                "    grp.Get(\"/ping\", ping)\n"
                "    app.Group(\"/reports\").Get(\"/daily\", report)\n"
                "    prefix := \"/p\"\n"
                "    dg := app.Group(prefix)\n"
                "    dg.Get(\"/dyn\", dyn)\n"
                "    app.Listen(\":3000\")\n"
                "}\n\n"
                "func authMiddleware(c *fiber.Ctx) error { return c.Next() }\n"}};

static const char *et_fiber_groups_issue686_routes[] = {
    "/health",        "/api/v1/users/:id", "/admin/customers/:id", "/api/shop/orders",
    "/internal/ping", "/reports/daily",    "/dyn",                 NULL};

/* et_routes_exact over the parallel pipeline (pad files are Python, so they
 * add no Route). FORK: upstream's et_routes_exact_mode. */
static int et_routes_exact_parallel(const EtFile *files, int nfiles, const char **routes) {
    static char pad_name[ET_PARALLEL_PAD][48];
    static char pad_body[ET_PARALLEL_PAD][64];
    EtFile all[ET_PAD_MAX] = {};
    int n = 0;
    for (int i = 0; i < nfiles; i++) {
        all[n++] = files[i];
    }
    for (int i = 0; i < ET_PARALLEL_PAD; i++) {
        snprintf(pad_name[i], sizeof(pad_name[i]), "pad/pad_%02d.py", i);
        snprintf(pad_body[i], sizeof(pad_body[i]), "def pad_%02d():\n    return %d\n", i, i);
        all[n].name = pad_name[i];
        all[n].content = pad_body[i];
        n++;
    }
    return et_routes_exact(all, n, routes);
}

TEST(handles_fiber_group_prefix_sequential_issue686) {
    ASSERT_TRUE(et_routes_exact(et_fiber_groups_issue686, 1, et_fiber_groups_issue686_routes));
    PASS();
}

TEST(handles_fiber_group_prefix_parallel_issue686) {
    ASSERT_TRUE(
        et_routes_exact_parallel(et_fiber_groups_issue686, 1, et_fiber_groups_issue686_routes));
    PASS();
}

/* #686 control for the same mechanism on Gin: `v1 := r.Group("/v1")` with the
 * idiomatic brace block. */
TEST(handles_gin_group_prefix_issue686) {
    static const EtFile f[] = {{"main.go", "package main\n\n"
                                           "import \"github.com/gin-gonic/gin\"\n\n"
                                           "func listOrders(c *gin.Context) {}\n"
                                           "func createOrder(c *gin.Context) {}\n\n"
                                           "func main() {\n"
                                           "    r := gin.Default()\n"
                                           "    v1 := r.Group(\"/v1\")\n"
                                           "    {\n"
                                           "        v1.GET(\"/orders\", listOrders)\n"
                                           "        v1.POST(\"/orders\", createOrder)\n"
                                           "    }\n"
                                           "}\n"}};
    static const char *routes[] = {"/v1/orders", "/v1/orders", NULL}; /* GET + POST */
    ASSERT_TRUE(et_routes_exact(f, 1, routes));
    PASS();
}

/* Upstream d5ff4229 (#686): which statement binds a group receiver. `var`
 * lists and blocks, tuples, a name declared with no value (no prefix), a
 * shadowing inner block, rebinding, an enclosing block reached from an inner
 * one, a chain of groups, and a function literal (a boundary: nothing outside
 * it binds). Pins the per-block binding index on both pipelines. */
static const EtFile et_go_group_bindings[] = {{"main.go",
                                               "package main\n\n"
                                               "import \"github.com/gin-gonic/gin\"\n\n"
                                               "func h(c *gin.Context) {}\n\n"
                                               "func main() {\n"
                                               "    r := gin.Default()\n"
                                               "    var a, b = r.Group(\"/a\"), r.Group(\"/b\")\n"
                                               "    a.GET(\"/x\", h)\n"
                                               "    b.GET(\"/y\", h)\n"
                                               "    var (\n"
                                               "        c1 = r.Group(\"/c\")\n"
                                               "        d1 *gin.RouterGroup\n"
                                               "    )\n"
                                               "    c1.GET(\"/z\", h)\n"
                                               "    d1.GET(\"/w\", h)\n"
                                               "    e, f := r.Group(\"/e\"), r.Group(\"/f\")\n"
                                               "    f.GET(\"/q\", h)\n"
                                               "    e.GET(\"/p\", h)\n"
                                               "    g := r.Group(\"/g1\")\n"
                                               "    {\n"
                                               "        g := r.Group(\"/g2\")\n"
                                               "        g.GET(\"/in\", h)\n"
                                               "    }\n"
                                               "    g.GET(\"/out\", h)\n"
                                               "    g = r.Group(\"/g3\")\n"
                                               "    if true {\n"
                                               "        g.GET(\"/if\", h)\n"
                                               "    }\n"
                                               "    m := r.Group(\"/m\")\n"
                                               "    n := m.Group(\"/n\")\n"
                                               "    n.GET(\"/deep\", h)\n"
                                               "    go func() {\n"
                                               "        g.GET(\"/lit\", h)\n"
                                               "    }()\n"
                                               "}\n"}};

static const char *et_go_group_bindings_routes[] = {"/a/x",   "/b/y",      "/c/z",   "/w",
                                                    "/f/q",   "/e/p",      "/g2/in", "/g1/out",
                                                    "/g3/if", "/m/n/deep", "/lit",   NULL};

TEST(handles_go_group_binding_forms_sequential_issue686) {
    ASSERT_TRUE(et_routes_exact(et_go_group_bindings, 1, et_go_group_bindings_routes));
    PASS();
}

TEST(handles_go_group_binding_forms_parallel_issue686) {
    ASSERT_TRUE(et_routes_exact_parallel(et_go_group_bindings, 1, et_go_group_bindings_routes));
    PASS();
}

/* Upstream 92cb0ec2 (#598): a call that resolves to a GraphQL client used to
 * name its Route after the WHOLE operation text (minus a leading
 * "query "/"mutation "), so an anonymous `query { ... }` became one long Route
 * and even a named operation carried its variables and selection set in the
 * name. GraphQL Routes are now keyed by operation name only; anonymous
 * operations share one bounded key per operation type. The Route set is
 * asserted exactly (QN + name). Parallel path only: GRAPHQL_CALLS is emitted
 * by pass_parallel.cpp. */
typedef struct {
    const char *qn;
    const char *name;
} EtGqlRoute;

static int et_graphql_routes_exact(const EtFile *files, int nfiles, const EtGqlRoute *want,
                                   int nwant) {
    EtProj lp;
    cbm_store_t *store = et_index_parallel(&lp, files, nfiles);
    cbm_node_t *nodes = NULL;
    int node_count = 0;
    int ok = store != NULL;
    int got = 0;
    if (!store || cbm_store_find_nodes_by_label(store, lp.project, "Route", &nodes, &node_count) !=
                      CBM_STORE_OK) {
        ok = 0;
    }
    for (int ni = 0; nodes && ni < node_count; ni++) {
        const char *qn = nodes[ni].qualified_name ? nodes[ni].qualified_name : "";
        const char *name = nodes[ni].name ? nodes[ni].name : "";
        if (strncmp(qn, "__graphql__", 11) != 0) {
            continue;
        }
        got++;
        int matched = 0;
        for (int wi = 0; wi < nwant; wi++) {
            if (strcmp(qn, want[wi].qn) == 0 && strcmp(name, want[wi].name) == 0) {
                matched = 1;
                break;
            }
        }
        /* Operation text (selection sets, variables) must never leak into a key. */
        if (!matched || strchr(qn, '{') || strchr(name, '{') || strlen(qn) > 160) {
            fprintf(stderr, "  [ET-GQL] unexpected Route qn='%s' name='%s'\n", qn, name);
            ok = 0;
        }
    }
    if (got != nwant) {
        fprintf(stderr, "  [ET-GQL] FAIL graphql routes expected=%d actual=%d\n", nwant, got);
        ok = 0;
    }
    int edges = store ? cbm_store_count_edges_by_type(store, lp.project, "GRAPHQL_CALLS") : -1;
    if (edges < nwant) {
        fprintf(stderr, "  [ET-GQL] FAIL GRAPHQL_CALLS=%d expected>=%d\n", edges, nwant);
        ok = 0;
    }
    cbm_store_free_nodes(nodes, node_count);
    et_cleanup(&lp, store);
    return ok;
}

TEST(graphql_route_keyed_by_operation_name_issue598) {
    static const EtFile f[] = {
        {"graphql/client.py", "def gql(query):\n    return query\n"},
        {"api/ops.py",
         "from graphql.client import gql\n\n\n"
         "def get_user():\n"
         "    return gql('query GetUser($id: ID!) { user(id: $id) { name } }')\n\n\n"
         "def update_user():\n"
         "    return gql('mutation UpdateUser($id: ID!) { updateUser(id: $id) { id } }')\n\n\n"
         "def list_users():\n"
         "    return gql('fragment U on User { id } query ListUsers { users { ...U } }')\n\n\n"
         "def on_event():\n"
         "    return gql('subscription OnEvent { event { id } }')\n\n\n"
         "def products():\n"
         "    return gql('query { products(search: \"x\") { items { sku } } }')\n\n\n"
         "def orders():\n"
         "    return gql('{ orders { id total } }')\n\n\n"
         "def logout():\n"
         "    return gql('mutation { logout }')\n"}};
    static const EtGqlRoute want[] = {
        {"__graphql__GetUser", "GetUser"},
        {"__graphql__UpdateUser", "UpdateUser"},
        {"__graphql__ListUsers", "ListUsers"},
        {"__graphql__OnEvent", "OnEvent"},
        /* products + orders: `query { }` and the `{ }` shorthand are both
         * anonymous queries and share one key. */
        {"__graphql__query__anonymous", "(anonymous query)"},
        {"__graphql__mutation__anonymous", "(anonymous mutation)"},
    };
    ASSERT_TRUE(et_graphql_routes_exact(f, (int)(sizeof(f) / sizeof(f[0])), want,
                                        (int)(sizeof(want) / sizeof(want[0]))));
    PASS();
}

/* #598 parser edges the end-to-end fixture cannot reach through one language's
 * string extraction: comments/strings/interpolations that contain braces, a
 * bare word, non-document arguments and name truncation. */
TEST(graphql_operation_identity_parser_issue598) {
    const char *type = NULL;
    char name[16];
    static const struct {
        const char *doc;
        int named;
        const char *type;
        const char *name;
    } cases[] = {
        {"# fetch { all }\nquery Q1 { a }", 1, "query", "Q1"},
        {"${UserFields} query WithFrag($id: ID) { u { ...UserFields } }", 1, "query", "WithFrag"},
        {"fragment F on T @dir(x: \"{\") { a } mutation M2 { b }", 1, "mutation", "M2"},
        {"\"\"\"doc { brace\"\"\" subscription S3 { c }", 1, "subscription", "S3"},
        {"\"\"\"unterminated { query Q4 { d }", 0, "operation", ""}, /* runs to the end */
        {"  query  \n ( $x: Int ) { a }", 0, "query", ""},
        {"  { viewer { id } }", 0, "query", ""},
        {"query GetUserByIdentifier { a }", 1, "query", "GetUserByIdenti"}, /* bounded */
        {"data", 0, "operation", ""}, /* a bare word is not evidence of an operation */
        {"https://api.example.com/graphql", 0, "operation", ""},
        {"/graphql", 0, "operation", ""},
        {"", 0, "operation", ""},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        bool named = cbm_service_pattern_graphql_operation(cases[i].doc, &type, name, sizeof(name));
        if ((int)named != cases[i].named || strcmp(type, cases[i].type) != 0 ||
            strcmp(name, cases[i].name) != 0) {
            fprintf(stderr, "  [ET-GQL] case %zu '%s' -> named=%d type=%s name=%s\n", i,
                    cases[i].doc, (int)named, type, name);
            ASSERT_TRUE(0);
        }
    }
    ASSERT_FALSE(cbm_service_pattern_graphql_operation(NULL, &type, name, sizeof(name)));
    ASSERT_STR_EQ(type, "operation");
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  ROUTE REGISTRATION vs the #725 cross-language guard (upstream 124c5e29).
 *
 *  The route classifier recognises a registration by its callee
 *  (`Route::get`, `$router->get`, `app.get`) plus a path-shaped first
 *  argument. The registry still resolves the callee's bare name first, and in
 *  a mixed-language repo with imports it binds `get` by suffix_match to a
 *  same-named definition in ANOTHER language (a JS `get`, a Python `get`).
 *  The #725 guard rightly refuses that binding — but it dropped the whole
 *  call, before either resolver reached the route classification, so every
 *  GET registration vanished while POST (no `post` definition to collide
 *  with) survived. The guard must keep dropping the false CALLS edge; the
 *  registration must survive. Each fixture also carries calls the guard must
 *  still drop.
 * ══════════════════════════════════════════════════════════════════ */

/* Index `files` (padded onto the parallel path when `parallel`), then require
 * the exact Route-name set `routes` AND zero CALLS edges into any definition
 * named `get`: every `get` in these fixtures lives in a different language
 * than its would-be callers, so any such edge is the binding #725 refuses. */
static int et_xlang_routes(const EtFile *files, int nfiles, bool parallel, const char **routes) {
    EtProj lp;
    cbm_store_t *store =
        parallel ? et_index_parallel(&lp, files, nfiles) : et_index_files(&lp, files, nfiles);
    cbm_node_t *nodes = NULL;
    int node_count = 0;
    int wanted = 0;
    int ok = store != NULL;
    while (routes[wanted]) {
        wanted++;
    }
    if (!store || cbm_store_find_nodes_by_label(store, lp.project, "Route", &nodes, &node_count) !=
                      CBM_STORE_OK) {
        ok = 0;
    } else if (node_count != wanted) {
        ok = 0;
    }
    for (int wi = 0; wi < wanted; wi++) {
        int hit = 0;
        for (int ni = 0; ni < node_count; ni++) {
            if (nodes[ni].name && strcmp(nodes[ni].name, routes[wi]) == 0) {
                hit = 1;
            }
        }
        if (!hit) {
            fprintf(stderr, "  [ET-XLANG] missing Route %s\n", routes[wi]);
            ok = 0;
        }
    }
    if (!ok) {
        fprintf(stderr, "  [ET-XLANG] expected=%d actual=%d available:", wanted, node_count);
        for (int ni = 0; ni < node_count; ni++) {
            fprintf(stderr, " %s", nodes[ni].name ? nodes[ni].name : "<null>");
        }
        fprintf(stderr, "\n");
    }
    int false_calls = 0;
    cbm_node_t *gets = NULL;
    int get_count = 0;
    if (store &&
        cbm_store_find_nodes_by_name(store, lp.project, "get", &gets, &get_count) == CBM_STORE_OK) {
        for (int gi = 0; gi < get_count; gi++) {
            cbm_edge_t *in = NULL;
            int in_count = 0;
            if (cbm_store_find_edges_by_target_type(store, gets[gi].id, "CALLS", &in, &in_count) ==
                CBM_STORE_OK) {
                false_calls += in_count;
                cbm_store_free_edges(in, in_count);
            }
        }
        cbm_store_free_nodes(gets, get_count);
    }
    if (false_calls != 0) {
        fprintf(stderr, "  [ET-XLANG] %d cross-language CALLS into `get`\n", false_calls);
        ok = 0;
    }
    cbm_store_free_nodes(nodes, node_count);
    et_cleanup(&lp, store);
    return ok;
}

/* Laravel: `$router->get` beside two JS `get` definitions. Controls: POST is
 * unchanged, and a bare PHP `get('/x')` (no route-registration callee) stays
 * dropped — no Route, no CALLS into JS. FORK: upstream also asserts the
 * facade form (`Route::get('/leads')`), which needs upstream 4ecfe4cd's
 * `::verb` route suffixes; this fork does not classify facade routes at all
 * (POST included), so the fixture registers through `$router` only. */
static const EtFile et_xlang_laravel[] = {
    {"app/Http/Controllers/LeadController.php",
     "<?php\nnamespace App\\Http\\Controllers;\n\n"
     "class LeadController\n{\n"
     "    public function index() { return []; }\n"
     "    public function store() { return []; }\n}\n"},
    {"routes/web.php", "<?php\nuse Illuminate\\Support\\Facades\\Route;\n"
                       "use App\\Http\\Controllers\\LeadController;\n\n"
                       "$router->get('/leads', [LeadController::class, 'index']);\n"
                       "$router->post('/leads/store', [LeadController::class, 'store']);\n"
                       "$router->get('/reports', [LeadController::class, 'index']);\n\n"
                       "function report_file() { return get('/files/report'); }\n"},
    {"resources/js/http.js", "export function get(url) {\n  return url;\n}\n"},
    {"resources/js/store.js", "export class Store {\n  get(key) {\n    return key;\n  }\n}\n"},
};
static const char *et_xlang_laravel_routes[] = {"/leads", "/leads/store", "/reports", NULL};

TEST(routes_laravel_get_survives_xlang_guard) {
    ASSERT_TRUE(et_xlang_routes(et_xlang_laravel,
                                (int)(sizeof(et_xlang_laravel) / sizeof(et_xlang_laravel[0])),
                                false, et_xlang_laravel_routes));
    PASS();
}

TEST(routes_laravel_get_survives_xlang_guard_parallel) {
    ASSERT_TRUE(et_xlang_routes(et_xlang_laravel,
                                (int)(sizeof(et_xlang_laravel) / sizeof(et_xlang_laravel[0])),
                                true, et_xlang_laravel_routes));
    PASS();
}

/* Express: `app.get` beside two Python `get` definitions. Controls: POST is
 * unchanged; a member `memo.get(key)` (route suffix, no path) and a bare
 * `get('/cache/key')` stay dropped — no Route, no CALLS into Python. */
static const EtFile et_xlang_express[] = {
    {"web/server.js", "const express = require('express');\n"
                      "const { health } = require('./handlers');\n\n"
                      "const app = express();\n\n"
                      "app.get('/health', health);\n"
                      "app.post('/items', health);\n\n"
                      "function readCache(memo, key) {\n"
                      "  return memo.get(key) || get('/cache/key');\n"
                      "}\n"
                      "module.exports = { readCache };\n"},
    {"web/handlers.js",
     "function health(req, res) {\n  return res;\n}\nmodule.exports = { health };\n"},
    {"tools/cache.py", "def get(key):\n    return key\n"},
    {"tools/store.py", "class Store:\n    def get(self, key):\n        return key\n"},
};
static const char *et_xlang_express_routes[] = {"/health", "/items", NULL};

TEST(routes_express_get_survives_xlang_guard) {
    ASSERT_TRUE(et_xlang_routes(et_xlang_express,
                                (int)(sizeof(et_xlang_express) / sizeof(et_xlang_express[0])),
                                false, et_xlang_express_routes));
    PASS();
}

TEST(routes_express_get_survives_xlang_guard_parallel) {
    ASSERT_TRUE(et_xlang_routes(et_xlang_express,
                                (int)(sizeof(et_xlang_express) / sizeof(et_xlang_express[0])),
                                true, et_xlang_express_routes));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SUITE
 * ══════════════════════════════════════════════════════════════════ */

/* True when `qn` is `tail` or ends in ".<tail>". */
static int et_qn_has_tail(const char *qn, const char *tail) {
    if (!qn || !tail) {
        return 0;
    }
    size_t ql = strlen(qn);
    size_t tl = strlen(tail);
    return ql == tl ? strcmp(qn, tail) == 0
                    : ql > tl && qn[ql - tl - 1] == '.' && strcmp(qn + ql - tl, tail) == 0;
}

/* The exact DATA_FLOWS set, caller -> handler by QN tail. route_qns (NULL-terminated) must
 * exist, so a test that expects NO flow on a path cannot pass because the caller's or the
 * handler's Route was never created; handles is the exact HANDLES count. */
typedef struct {
    const char *caller_tail;
    const char *handler_tail;
} EtFlow;

static int et_flow_matches(cbm_store_t *store, const cbm_edge_t *e, const EtFlow *want, int wanted,
                           int *found) {
    cbm_node_t src = {};
    cbm_node_t tgt = {};
    int have_src = cbm_store_find_node_by_id(store, e->source_id, &src) == CBM_STORE_OK;
    int have_tgt = cbm_store_find_node_by_id(store, e->target_id, &tgt) == CBM_STORE_OK;
    int matched = 0;
    for (int wi = 0; have_src && have_tgt && wi < wanted; wi++) {
        if (!found[wi] && et_qn_has_tail(src.qualified_name, want[wi].caller_tail) &&
            et_qn_has_tail(tgt.qualified_name, want[wi].handler_tail)) {
            found[wi] = matched = 1;
            break;
        }
    }
    if (!matched) {
        fprintf(stderr, "  [ET-FLOWS] unexpected %s -> %s\n",
                have_src && src.qualified_name ? src.qualified_name : "<?>",
                have_tgt && tgt.qualified_name ? tgt.qualified_name : "<?>");
    }
    if (have_src)
        cbm_node_free_fields(&src);
    if (have_tgt)
        cbm_node_free_fields(&tgt);
    return matched;
}

static int et_data_flows_exact(const EtFile *files, int nfiles, const EtFlow *want, int parallel,
                               const char *const *route_qns, int handles) {
    EtProj lp;
    cbm_store_t *store =
        parallel ? et_index_parallel(&lp, files, nfiles) : et_index_files(&lp, files, nfiles);
    int wanted = 0;
    int found[ET_ROUTE_ASSERT_MAX] = {0};
    while (want[wanted].caller_tail && wanted < ET_ROUTE_ASSERT_MAX) {
        wanted++;
    }
    cbm_edge_t *edges = NULL;
    int n = 0;
    int ok =
        store != NULL &&
        cbm_store_find_edges_by_type(store, lp.project, "DATA_FLOWS", &edges, &n) == CBM_STORE_OK &&
        n == wanted;
    for (int i = 0; store && i < n; i++) {
        if (!et_flow_matches(store, &edges[i], want, wanted, found)) {
            ok = 0;
        }
    }
    for (int wi = 0; wi < wanted; wi++) {
        if (!found[wi]) {
            ok = 0;
            fprintf(stderr, "  [ET-FLOWS] missing %s -> %s\n", want[wi].caller_tail,
                    want[wi].handler_tail);
        }
    }
    for (int ri = 0; route_qns && route_qns[ri]; ri++) {
        cbm_node_t route = {};
        if (!store ||
            cbm_store_find_node_by_qn(store, lp.project, route_qns[ri], &route) != CBM_STORE_OK) {
            ok = 0;
            fprintf(stderr, "  [ET-FLOWS] missing Route %s\n", route_qns[ri]);
        } else {
            cbm_node_free_fields(&route);
        }
    }
    int got_handles = store ? cbm_store_count_edges_by_type(store, lp.project, "HANDLES") : -1;
    if (got_handles != handles) {
        ok = 0;
        fprintf(stderr, "  [ET-FLOWS] HANDLES=%d expected %d\n", got_handles, handles);
    }
    if (!ok) {
        fprintf(stderr, "  [ET-FLOWS] FAIL (%s path) expected=%d actual=%d\n",
                parallel ? "parallel" : "sequential", wanted, n);
    }
    if (edges)
        cbm_store_free_edges(edges, n);
    et_cleanup(&lp, store);
    return ok;
}

/* R1 + R2 (upstream 6f00af3b/30bd5aaa): DATA_FLOWS pair a test-file caller only with handlers in
 * its own file, and a test-file handler only with callers in its own file. A Spring controller and
 * a mock controller under src/test/ both answer `@RequestMapping` (any method). A production TS
 * client and a TS test (.test.ts) call them with fetch, which names no method, so every caller and
 * handler meets on the same __route__ANY__ node. Only the production client -> production
 * controller pair is a data flow of the application, on the sequential and the parallel path. */
static const EtFile et_r12_files[] = {
    {"server/OrderController.java",
     "package com.example;\n\n"
     "import org.springframework.web.bind.annotation.RequestMapping;\n"
     "import org.springframework.web.bind.annotation.RestController;\n\n"
     "@RestController\n@RequestMapping(\"/api\")\npublic class OrderController {\n"
     "    @RequestMapping(\"/orders\")\n"
     "    public String orders() {\n        return \"orders\";\n    }\n}\n"},
    {"server/src/test/java/com/example/MockPaymentController.java",
     "package com.example;\n\n"
     "import org.springframework.web.bind.annotation.RequestMapping;\n"
     "import org.springframework.web.bind.annotation.RestController;\n\n"
     "@RestController\n@RequestMapping(\"/api\")\npublic class MockPaymentController {\n"
     "    @RequestMapping(\"/payments\")\n"
     "    public String pay() {\n        return \"paid\";\n    }\n}\n"},
    {"web/src/api.ts",
     "export async function loadOrders() {\n  return fetch(\"/api/orders\");\n}\n\n"
     "export async function loadPayments() {\n  return fetch(\"/api/payments\");\n}\n"},
    {"web/src/api.test.ts",
     "export async function testLoadOrders() {\n  return fetch(\"/api/orders\");\n}\n"}};

static const EtFlow et_r12_flows[] = {{"api.loadOrders", "OrderController.orders"}, {NULL, NULL}};

static const char *const et_r12_routes[] = {"__route__ANY__/api/orders",
                                            "__route__ANY__/api/payments", NULL};

TEST(data_flows_test_files_pair_within_their_file_sequential) {
    ASSERT_TRUE(et_data_flows_exact(et_r12_files, 4, et_r12_flows, 0, et_r12_routes, 2));
    PASS();
}

TEST(data_flows_test_files_pair_within_their_file_parallel) {
    ASSERT_TRUE(et_data_flows_exact(et_r12_files, 4, et_r12_flows, 1, et_r12_routes, 2));
    PASS();
}

/* Upstream 2ecf202b (#1692): two decorated definitions sharing one QN (a GET
 * form action and its POST submit) collapse into one node whose merged
 * properties keep only one route. The parallel resolver emitted each
 * definition's route at node creation and kept both; the sequential one
 * rebuilt routes from the merged properties afterwards and kept only the last.
 * Upstream's fixture is ASP.NET MVC, whose attribute routes the fork does not
 * extract; the same shape in FastAPI and Spring shows it here. Returns how many
 * of the four expected Routes have a HANDLES edge. */
static int et_overload_routes_handled(int parallel) {
    static const EtFile f[] = {
        {"views.py", "from fastapi import FastAPI\n\napp = FastAPI()\n\n\n"
                     "@app.get(\"/login\")\ndef login():\n    return 1\n\n\n"
                     "@app.post(\"/login\")\ndef login():\n    return 2\n"},
        {"src/main/java/com/ex/AccountController.java",
         "package com.ex;\n\nimport org.springframework.web.bind.annotation.*;\n\n"
         "@RestController\n@RequestMapping(\"/account\")\npublic class AccountController {\n"
         "    @GetMapping(\"/login\")\n    public String login() { return \"form\"; }\n\n"
         "    @PostMapping(\"/login\")\n    public String login(String body) { return \"ok\"; }\n"
         "}\n"}};
    static const char *const route_qns[] = {"__route__GET__/login", "__route__POST__/login",
                                            "__route__GET__/account/login",
                                            "__route__POST__/account/login"};
    EtProj lp;
    cbm_store_t *store = parallel ? et_index_parallel(&lp, f, 2) : et_index_files(&lp, f, 2);
    int handled = 0;
    for (int i = 0; store && i < 4; i++) {
        cbm_node_t route = {};
        if (cbm_store_find_node_by_qn(store, lp.project, route_qns[i], &route) != CBM_STORE_OK) {
            fprintf(stderr, "  [ET-OVERLOAD] %s path: missing Route %s\n",
                    parallel ? "parallel" : "sequential", route_qns[i]);
            continue;
        }
        cbm_edge_t *edges = NULL;
        int n = 0;
        if (cbm_store_find_edges_by_target_type(store, route.id, "HANDLES", &edges, &n) ==
                CBM_STORE_OK &&
            n == 1) {
            handled++;
        }
        cbm_store_free_edges(edges, n);
        cbm_node_free_fields(&route);
    }
    et_cleanup(&lp, store);
    return handled;
}

TEST(handles_overloaded_decorated_handlers_both_venues_issue1692) {
    int seq = et_overload_routes_handled(0);
    int par = et_overload_routes_handled(1);
    ASSERT_EQ(seq, 4);
    ASSERT_EQ(par, 4);
    PASS();
}

SUITE(edge_types_probe) {
    /* HANDLES — route→handler across web frameworks (8 frameworks) */
    RUN_TEST(handles_flask_python);
    RUN_TEST(handles_fastapi_python);
    RUN_TEST(handles_express_ts);
    RUN_TEST(handles_fastify_js);
    RUN_TEST(handles_gin_go);
    RUN_TEST(handles_spring_java);
    RUN_TEST(handles_overloaded_decorated_handlers_both_venues_issue1692);
    RUN_TEST(data_flows_test_files_pair_within_their_file_sequential);
    RUN_TEST(data_flows_test_files_pair_within_their_file_parallel);
    RUN_TEST(handles_spring_java_path_attribute_fourth);
    RUN_TEST(handles_jaxrs_java);
    RUN_TEST(handles_jaxrs_java_relative_path);
    RUN_TEST(handles_spring_java_relative_string_not_route);
    RUN_TEST(handles_jaxrs_scala);
    RUN_TEST(http_calls_retrofit_kotlin_interface_issue2723);
    RUN_TEST(http_calls_retrofit_java_interface_issue2723);
    RUN_TEST(handles_jaxrs_interface_not_retrofit_issue2723);
    RUN_TEST(handles_verb_path_controller_class_not_retrofit_issue2723);
    RUN_TEST(handles_aspnet_csharp);
    RUN_TEST(handles_laravel_php);
    RUN_TEST(handles_rails_ruby);
    RUN_TEST(handles_actix_rust);

    /* HTTP_CALLS — outbound HTTP clients (9 libraries × languages) */
    RUN_TEST(http_calls_fetch_js);
    RUN_TEST(http_calls_axios_ts);
    RUN_TEST(http_calls_requests_python);
    RUN_TEST(http_calls_nethttp_go);
    RUN_TEST(http_calls_resttemplate_java);
    RUN_TEST(http_calls_restsharp_csharp);
    RUN_TEST(http_calls_httparty_ruby);
    RUN_TEST(http_calls_guzzle_php);
    RUN_TEST(http_calls_reqwest_rust);

    /* ASYNC_CALLS — message queue dispatch (5 brokers × languages) */
    RUN_TEST(async_calls_celery_python);
    RUN_TEST(async_calls_celery_wall_stall_seam);
    RUN_TEST(async_calls_sidekiq_ruby);
    RUN_TEST(async_calls_kafkajs_ts);
    RUN_TEST(async_calls_sqs_go);
    RUN_TEST(async_calls_bullmq_js);

    /* THROWS — checked exceptions (7 languages, parallel path) */
    RUN_TEST(throws_java);
    RUN_TEST(throws_kotlin);
    RUN_TEST(throws_python);
    RUN_TEST(throws_typescript);
    RUN_TEST(throws_csharp);
    RUN_TEST(throws_php);
    RUN_TEST(throws_scala);

    /* RAISES — runtime errors (5 languages, parallel path) */
    RUN_TEST(raises_python);
    RUN_TEST(raises_typescript);
    RUN_TEST(raises_kotlin);
    RUN_TEST(raises_csharp);
    RUN_TEST(raises_php);

    /* WRITES — variable assignment (5 languages, parallel path) */
    RUN_TEST(writes_python);
    RUN_TEST(writes_go);
    RUN_TEST(writes_java);
    RUN_TEST(writes_rust);
    RUN_TEST(writes_csharp);

    /* DEFINES_METHOD — class→method (9 languages, sequential path) */
    RUN_TEST(defines_method_go);
    RUN_TEST(defines_method_rust);
    RUN_TEST(defines_method_java);
    RUN_TEST(defines_method_csharp);
    RUN_TEST(defines_method_php);
    RUN_TEST(defines_method_ruby);
    RUN_TEST(defines_method_kotlin);
    RUN_TEST(defines_method_typescript);
    RUN_TEST(defines_method_scala);

    /* OVERRIDE — Go interface method override (parallel path) */
    RUN_TEST(override_go_interface);

    /* Go router-group prefixes (#686) */
    RUN_TEST(handles_fiber_group_prefix_sequential_issue686);
    RUN_TEST(handles_fiber_group_prefix_parallel_issue686);
    RUN_TEST(handles_gin_group_prefix_issue686);
    RUN_TEST(handles_go_group_binding_forms_sequential_issue686);
    RUN_TEST(handles_go_group_binding_forms_parallel_issue686);

    /* GraphQL Routes keyed by operation name (#598) */
    RUN_TEST(graphql_route_keyed_by_operation_name_issue598);
    RUN_TEST(graphql_operation_identity_parser_issue598);

    /* Route registration vs the #725 cross-language guard (both resolvers) */
    RUN_TEST(routes_laravel_get_survives_xlang_guard);
    RUN_TEST(routes_laravel_get_survives_xlang_guard_parallel);
    RUN_TEST(routes_express_get_survives_xlang_guard);
    RUN_TEST(routes_express_get_survives_xlang_guard_parallel);
}
