/*
 * pass_cross_repo.c — Cross-repo intelligence: match Routes, Channels, and
 * async topics across indexed projects to create CROSS_* edges.
 *
 * For each HTTP_CALLS/ASYNC_CALLS edge in the source project, looks up the
 * target Route QN in other project DBs. For each Channel node with EMITS
 * edges, looks for matching LISTENS_ON in other projects (and vice versa).
 *
 * Edges are written bidirectionally: both source and target project DBs
 * get a CROSS_* edge so the link is visible from either side. (An async call
 * is recorded on the caller's side only.)
 *
 * A pair of projects is matched in both directions whichever of the two the
 * pass runs from, and written in one transaction per database: a pair that
 * fails keeps the edges it had.
 */
#include "pipeline/pass_cross_repo.h"
#include "pipeline/pipeline_internal.h" // cbm_route_canon_path
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/str_util.h" // cbm_is_project_index_db
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "service_patterns.h" // cbm_service_pattern_http_method (#2768)

#include <sqlite3/sqlite3.h>
#include <yyjson/yyjson.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

/* ── Constants ───────────────────────────────────────────────────── */

enum {
    CR_PATH_BUF = 1024,
    CR_DB_EXT_LEN = 3, /* strlen(".db") */
    CR_INIT_CAP = 32,
    CR_COL_3 = 3,
    CR_COL_4 = 4,
    CR_SCHEME_SKIP = 3,          /* strlen("://") */
    CR_IPV4_LOOPBACK_PREFIX = 4, /* strlen("127.") */
    CR_IPV6_MAX_GROUPS = 8,
    CR_ROUTE_PREFIX_LEN = 9, /* strlen("__route__") */
    CR_ANY_LEN = 3,          /* strlen("ANY") */
};

#define CR_MS_PER_SEC 1000.0
#define CR_NS_PER_MS 1000000.0

/* TLS buffer for integer-to-string in log calls. */
static CBM_TLS char cr_ibuf[CBM_SZ_32];
static const char *cr_itoa(int v) {
    snprintf(cr_ibuf, sizeof(cr_ibuf), "%d", v);
    return cr_ibuf;
}

/* ── Helpers ─────────────────────────────────────────────────────── */

static const char *cr_cache_dir(void) {
    const char *dir = cbm_resolve_cache_dir();
    return dir ? dir : cbm_tmpdir();
}

static void cr_db_path(const char *project, char *buf, size_t bufsz) {
    snprintf(buf, bufsz, "%s/%s.db", cr_cache_dir(), project);
}

/* A stored properties blob, parsed. Properties hold source text as its bytes,
 * which need not be UTF-8. An absent or unparseable blob has no properties. */
struct cr_props {
    yyjson_doc *doc;
    explicit cr_props(const char *json)
        : doc(json ? yyjson_read(json, strlen(json), YYJSON_READ_ALLOW_INVALID_UNICODE) : NULL) {}
    ~cr_props() {
        yyjson_doc_free(doc);
    }
    cr_props(const cr_props &) = delete;
    cr_props &operator=(const cr_props &) = delete;
    yyjson_val *root() const {
        return yyjson_doc_get_root(doc);
    }
    /* The string property `key`, whole and with its escapes decoded; "" when
     * there is none. (A scan to the next quote stopped at an escaped one, and a
     * fixed buffer cut a long URL short: both matched the wrong route.) */
    std::string str(const char *key) const {
        yyjson_val *val = yyjson_obj_get(root(), key);
        const char *v = yyjson_get_str(val);
        /* No route or channel has a NUL in its name, and what precedes one
         * names another. */
        return v && strlen(v) == yyjson_get_len(val) ? v : "";
    }
};

/* The properties of one far end of a CROSS_* edge. The writer escapes every
 * value: names, paths and URLs come from indexed source, and a malformed blob
 * fails the generated columns of the edges table. "" when out of memory. */
static std::string build_cross_props(const std::string &target_project,
                                     const std::string &target_function,
                                     const std::string &target_file,
                                     const std::string &url_or_channel, const char *key,
                                     const std::string &extra_val) {
    std::string out;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    if (root) {
        yyjson_mut_doc_set_root(doc, root);
        bool ok = yyjson_mut_obj_add_str(doc, root, "target_project", target_project.c_str()) &&
                  yyjson_mut_obj_add_str(doc, root, "target_function", target_function.c_str()) &&
                  yyjson_mut_obj_add_str(doc, root, "target_file", target_file.c_str());
        if (ok && !url_or_channel.empty()) {
            ok = yyjson_mut_obj_add_str(doc, root, key, url_or_channel.c_str());
        }
        if (ok && !extra_val.empty()) {
            ok = yyjson_mut_obj_add_str(doc, root, "transport", extra_val.c_str());
        }
        char *json = ok ? yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE, NULL) : NULL;
        out = json ? json : "";
        free(json);
    }
    yyjson_mut_doc_free(doc);
    return out;
}

#define CR_CROSS_TYPES_SQL                                                                \
    "type IN ('CROSS_HTTP_CALLS','CROSS_ASYNC_CALLS','CROSS_CHANNEL','CROSS_GRPC_CALLS'," \
    "'CROSS_GRAPHQL_CALLS','CROSS_TRPC_CALLS')"

/* One far end of a CROSS_* edge: the object build_cross_props writes for it. */
struct cr_far_end {
    std::string text;
    bool declaration; /* in a .proto: it goes after the code that serves the rpc */
    bool operator<(const cr_far_end &o) const {
        return declaration != o.declaration ? o.declaration : text < o.text;
    }
    bool operator==(const cr_far_end &o) const {
        return text == o.text;
    }
};

/* Append the far ends that the edge properties `json` list and `keep` accepts
 * by project (NULL: not recorded, as in a "{}" of an earlier version). The
 * edges table is UNIQUE(source, target, type) and a handler has one edge to its
 * Route whoever calls it, so one edge names several: `targets` holds them all,
 * and the top level repeats the first. False when out of memory. */
template <typename Keep>
static bool cr_far_ends_read(const char *json, Keep keep, std::vector<cr_far_end> *out) {
    static const char PROTO[] = ".proto";
    cr_props props(json);
    yyjson_val *root = props.root();
    yyjson_val *list = yyjson_obj_get(root, "targets");
    size_t count = list ? yyjson_arr_size(list) : (root ? 1 : 0);
    yyjson_val *one = list ? yyjson_arr_get_first(list) : root;
    for (size_t i = 0; i < count; i++, one = unsafe_yyjson_get_next(one)) {
        if (!keep(yyjson_get_str(yyjson_obj_get(one, "target_project")))) {
            continue;
        }
        char *text =
            yyjson_val_write_opts(one, YYJSON_WRITE_ALLOW_INVALID_UNICODE, NULL, NULL, NULL);
        if (!text) {
            return false;
        }
        const char *file = yyjson_get_str(yyjson_obj_get(one, "target_file"));
        size_t len = file ? strlen(file) : 0;
        bool proto =
            len >= sizeof(PROTO) && strcmp(file + len - (sizeof(PROTO) - SKIP_ONE), PROTO) == 0;
        out->push_back({text, proto});
        free(text);
    }
    return true;
}

/* The properties of an edge with these far ends, in their fixed order and each
 * once. ends must not be empty. */
static std::string cr_far_ends_props(std::vector<cr_far_end> *ends) {
    std::sort(ends->begin(), ends->end());
    ends->erase(std::unique(ends->begin(), ends->end()), ends->end());
    std::string out = ends->front().text;
    if (ends->size() > SKIP_ONE) {
        out.pop_back(); /* reopen the object */
        const char *sep = ",\"targets\":[";
        for (const cr_far_end &end : *ends) {
            out += sep;
            out += end.text;
            sep = ",";
        }
        out += "]}";
    }
    return out;
}

/* Replace the properties of edge `id`, or delete it when `props` is empty. */
static bool cr_edge_rewrite(struct sqlite3 *db, int64_t id, const std::string &props) {
    sqlite3_stmt *s = NULL;
    bool ok = sqlite3_prepare_v2(db,
                                 props.empty() ? "DELETE FROM edges WHERE id = ?1"
                                               : "UPDATE edges SET properties = ?2 WHERE id = ?1",
                                 CBM_NOT_FOUND, &s, NULL) == SQLITE_OK &&
              sqlite3_bind_int64(s, SKIP_ONE, id) == SQLITE_OK &&
              (props.empty() || sqlite3_bind_text(s, PAIR_LEN, props.c_str(), CBM_NOT_FOUND,
                                                  SQLITE_STATIC) == SQLITE_OK) &&
              sqlite3_step(s) == SQLITE_DONE;
    return sqlite3_finalize(s) == SQLITE_OK && ok;
}

/* Remove from project's CROSS_* edges every far end that `keep` refuses, and
 * the edges left with none. `mentions` narrows the scan to edges whose
 * properties hold that text (NULL: all). Runs in the caller's transaction. */
template <typename Keep>
static bool cr_edges_filter(cbm_store_t *store, const char *project, const char *mentions,
                            Keep keep) {
    struct sqlite3 *db = cbm_store_get_db(store);
    sqlite3_stmt *s = NULL;
    if (!db || sqlite3_prepare_v2(db,
                                  "SELECT id, properties FROM edges WHERE project = ?1 "
                                  "AND " CR_CROSS_TYPES_SQL
                                  " AND (?2 IS NULL OR instr(properties, ?2) > 0)",
                                  CBM_NOT_FOUND, &s, NULL) != SQLITE_OK) {
        sqlite3_finalize(s);
        return false;
    }
    sqlite3_bind_text(s, SKIP_ONE, project, CBM_NOT_FOUND, SQLITE_STATIC);
    sqlite3_bind_text(s, PAIR_LEN, mentions, CBM_NOT_FOUND, SQLITE_STATIC);
    /* Applied after the scan: an UPDATE of a table being read may repeat or
     * skip its rows. */
    std::vector<std::pair<int64_t, std::string>> changes;
    bool ok = true;
    int rc = SQLITE_DONE;
    while (ok && (rc = sqlite3_step(s)) == SQLITE_ROW) {
        bool dropped = false;
        auto note = [&keep, &dropped](const char *other) {
            bool kept = keep(other);
            dropped = dropped || !kept;
            return kept;
        };
        const char *props = (const char *)sqlite3_column_text(s, SKIP_ONE);
        std::vector<cr_far_end> left;
        ok = cr_far_ends_read(props, note, &left);
        if (left.empty() && !dropped) {
            dropped = !keep(NULL); /* unparseable: says nothing about any project */
        }
        if (ok && dropped) {
            changes.emplace_back(sqlite3_column_int64(s, 0),
                                 left.empty() ? std::string() : cr_far_ends_props(&left));
        }
    }
    ok = sqlite3_finalize(s) == SQLITE_OK && ok && rc == SQLITE_DONE;
    for (size_t i = 0; ok && i < changes.size(); i++) {
        ok = cr_edge_rewrite(db, changes[i].first, changes[i].second);
    }
    return ok;
}

/* Drop what project's CROSS_* edges say about the project `other`. */
static bool cr_forget_project(cbm_store_t *store, const char *project, const char *other) {
    return cr_edges_filter(store, project, other,
                           [other](const char *p) { return !p || strcmp(p, other) != 0; });
}

/* Drop the far ends of project's CROSS_* edges in any project but those in
 * keep (and those whose project is unknown). */
static bool cr_forget_all_except(cbm_store_t *store, const char *project,
                                 const std::vector<std::string> &keep) {
    if (cbm_store_begin(store) != CBM_STORE_OK) {
        return false;
    }
    bool ok = cr_edges_filter(store, project, NULL, [&keep](const char *p) {
        return p && std::find(keep.begin(), keep.end(), p) != keep.end();
    });
    ok = ok && cbm_store_commit(store) == CBM_STORE_OK;
    if (!ok) {
        (void)cbm_store_rollback(store);
    }
    return ok;
}

/* One project of the pair being matched. */
struct cr_side {
    cbm_store_t *store;
    const char *project;
    struct sqlite3 *db;
};

/* A CROSS_* edge to write, with the far ends found for it. */
struct cr_pending_edge {
    const cr_side *side;
    int64_t from_id;
    int64_t to_id;
    const char *type;
    std::vector<std::string> far_ends; /* build_cross_props */
};

/* The links of one pair of projects. The matchers only read; the edges are
 * written once they all ended (cr_pair_write), each once: a handler has one
 * edge for all its callers, and growing it per call read and wrote the whole
 * list each time. */
struct cr_pair {
    std::vector<cr_pending_edge> edges;
    std::map<std::tuple<const cr_side *, int64_t, int64_t, std::string>, size_t> by_key;
    bool failed = false; /* a query failed or memory ran out */

    void add(const cr_side *side, int64_t from_id, int64_t to_id, const char *type,
             const std::string &far_end) {
        if (far_end.empty()) {
            failed = true;
            return;
        }
        auto slot =
            by_key.emplace(std::make_tuple(side, from_id, to_id, std::string(type)), edges.size());
        if (slot.second) {
            edges.push_back({side, from_id, to_id, type, {}});
        }
        edges[slot.first->second].far_ends.push_back(far_end);
    }
};

/* Write one CROSS_* edge: its far ends join those of the edge that is there, so
 * a pair reached again changes nothing (#523). */
static bool cr_write_edge(const cr_pending_edge &edge) {
    struct sqlite3 *db = edge.side->db;
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT id, properties FROM edges WHERE source_id = ?1 "
                           "AND target_id = ?2 AND type = ?3",
                           CBM_NOT_FOUND, &s, NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_int64(s, SKIP_ONE, edge.from_id);
    sqlite3_bind_int64(s, PAIR_LEN, edge.to_id);
    sqlite3_bind_text(s, CR_COL_3, edge.type, CBM_NOT_FOUND, SQLITE_STATIC);
    auto known = [](const char *p) { return p != NULL; };
    std::vector<cr_far_end> ends;
    int64_t id = 0;
    bool ok = true;
    int rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        id = sqlite3_column_int64(s, 0);
        ok = cr_far_ends_read((const char *)sqlite3_column_text(s, SKIP_ONE), known, &ends);
    }
    ok = sqlite3_finalize(s) == SQLITE_OK && ok;
    for (size_t i = 0; ok && i < edge.far_ends.size(); i++) {
        ok = cr_far_ends_read(edge.far_ends[i].c_str(), known, &ends);
    }
    if (!ok || ends.empty()) {
        return false;
    }
    std::string props = cr_far_ends_props(&ends);
    if (id > 0) {
        return cr_edge_rewrite(db, id, props);
    }
    cbm_edge_t added = {
        .project = edge.side->project,
        .source_id = edge.from_id,
        .target_id = edge.to_id,
        .type = edge.type,
        .properties_json = props.c_str(),
    };
    return cbm_store_insert_edge(edge.side->store, &added) > 0;
}

/* Replace what the two projects say about each other with the links in `pair`.
 * Runs in the transactions of cr_match_pair. */
static bool cr_pair_write(const cr_side *a, const cr_side *b, const cr_pair &pair) {
    bool ok = !pair.failed && cr_forget_project(a->store, a->project, b->project) &&
              cr_forget_project(b->store, b->project, a->project);
    for (size_t i = 0; ok && i < pair.edges.size(); i++) {
        ok = cr_write_edge(pair.edges[i]);
    }
    return ok;
}

/* Prepare a query whose ?1 is the project of `side`. NULL, and the pair
 * failed, on an error. */
static sqlite3_stmt *cr_prepare(cr_pair *pair, const cr_side *side, const char *sql) {
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(side->db, sql, CBM_NOT_FOUND, &s, NULL) != SQLITE_OK ||
        sqlite3_bind_text(s, SKIP_ONE, side->project, CBM_NOT_FOUND, SQLITE_STATIC) != SQLITE_OK) {
        sqlite3_finalize(s);
        pair->failed = true;
        return NULL;
    }
    return s;
}

/* Step to the next row. At the end, or on an error (which fails the pair: a
 * partial scan would drop links), finalizes and returns false. */
static bool cr_next(cr_pair *pair, sqlite3_stmt *s) {
    int rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        return true;
    }
    pair->failed = pair->failed || rc != SQLITE_DONE;
    sqlite3_finalize(s);
    return false;
}

/* Strip "scheme://host[:port]" from a stored HTTP_CALLS url, returning the
 * path. url_path property values are stored raw from the call's first string
 * argument, so they can be full URLs ("scheme://host:port/v2/x") — and
 * cbm_route_canon_path only canonicalizes placeholder syntax, never strips
 * authorities. Returns "/" for a URL with no path after the host (a request
 * against the bare base URL targets the root route). (#523) */
static const char *cr_url_path(const char *url) {
    if (!url) {
        return url;
    }
    const char *scheme_end = strstr(url, "://");
    if (!scheme_end) {
        return url; /* already a bare path */
    }
    const char *path_start = strchr(scheme_end + CR_SCHEME_SKIP, '/');
    return path_start ? path_start : "/";
}

/* True when the IPv6 literal s[0..len) (brackets and any %zone stripped) is
 * ::1 in any spelling: zero groups, at most one "::", last group 1. */
static bool cr_ipv6_is_loopback(const char *s, size_t len) {
    const char *zone = (const char *)memchr(s, '%', len);
    if (zone) {
        len = (size_t)(zone - s);
    }
    const char *last = s + len;
    while (last > s && last[-1] != ':') {
        last--;
    }
    if (last == s) {
        return false; /* no colon: not an IPv6 literal */
    }
    size_t last_len = (size_t)(s + len - last);
    size_t zeros = strspn(last, "0");
    if (last_len == 0 || zeros != last_len - SKIP_ONE || last[last_len - SKIP_ONE] != '1') {
        return false;
    }
    int groups = 1;
    int double_colons = 0;
    for (const char *p = s; p < last; p++) {
        if (*p == ':') {
            groups++;
            if (p + SKIP_ONE < s + len && p[SKIP_ONE] == ':') {
                double_colons++;
            }
        } else if (*p != '0') {
            return false;
        }
    }
    return double_colons <= SKIP_ONE && groups <= CR_IPV6_MAX_GROUPS + SKIP_ONE &&
           (double_colons == SKIP_ONE || groups == CR_IPV6_MAX_GROUPS);
}

/* True when url names a host other than this machine: "scheme://host/..."
 * with a host that is not localhost or a loopback address. Such a call goes
 * to another service even when the caller serves the same path itself, so
 * the #1459 caller-local floor must not swallow it. */
static bool cr_url_names_remote_host(const char *url) {
    const char *scheme_end = url ? strstr(url, "://") : NULL;
    if (!scheme_end) {
        return false; /* a bare path: same origin */
    }
    const char *host = scheme_end + CR_SCHEME_SKIP;
    const char *at = strpbrk(host, "@/");
    if (at && *at == '@') {
        host = at + SKIP_ONE; /* drop userinfo */
    }
    /* A bracketed IPv6 literal holds colons: the host runs to the bracket. */
    const char *close = host[0] == '[' ? strchr(host, ']') : NULL;
    size_t len = close ? (size_t)(close - host) + SKIP_ONE : strcspn(host, ":/?#");
    if (len == 0) {
        return false;
    }
    if (close && cr_ipv6_is_loopback(host + SKIP_ONE, len - PAIR_LEN)) {
        return false;
    }
    static const char *const loopback[] = {"localhost", "0.0.0.0"};
    for (const char *name : loopback) {
        if (strlen(name) == len && strncasecmp(host, name, len) == 0) {
            return false;
        }
    }
    /* 127.0.0.0/8 is loopback as a whole, not only 127.0.0.1. */
    if (len > CR_IPV4_LOOPBACK_PREFIX && strncmp(host, "127.", CR_IPV4_LOOPBACK_PREFIX) == 0 &&
        strspn(host, "0123456789.") >= len) {
        return false;
    }
    return true;
}

/* A definition at one end of a link. */
struct cr_code {
    int64_t id = 0;
    std::string name;
    std::string file;
};

static std::string cr_column_text(sqlite3_stmt *s, int column) {
    const char *text = (const char *)sqlite3_column_text(s, column);
    return text ? text : "";
}

/* Look up a node's name and file_path by id. */
static cr_code lookup_node_info(cr_pair *pair, const cr_side *side, int64_t node_id) {
    cr_code node;
    node.id = node_id;
    sqlite3_stmt *s =
        cr_prepare(pair, side, "SELECT name, file_path FROM nodes WHERE id = ?2 AND project = ?1");
    if (s) {
        sqlite3_bind_int64(s, PAIR_LEN, node_id);
        while (cr_next(pair, s)) {
            node.name = cr_column_text(s, 0);
            node.file = cr_column_text(s, SKIP_ONE);
        }
    }
    return node;
}

/* ── Phase A: HTTP Route matching ────────────────────────────────── */

/* The Route a call reaches in the other project, and the code that serves it. */
struct cr_route_hit {
    int64_t route_id = 0;
    cr_code handler; /* id 0: no such Route, or nothing serves it */
};

/* Find a Route node by QN and the handler its HANDLES edge names. The code
 * that serves an rpc goes before its .proto declaration. The nodes indexes all
 * start with the project, so a lookup without it reads the whole table. */
static cr_route_hit find_route_handler(cr_pair *pair, const cr_side *side,
                                       const std::string &route_qn) {
    cr_route_hit hit;
    sqlite3_stmt *s =
        cr_prepare(pair, side,
                   "SELECT r.id, n.id, n.name, n.file_path FROM nodes r "
                   "JOIN edges e ON e.target_id = r.id AND e.type = 'HANDLES' "
                   "JOIN nodes n ON n.id = e.source_id "
                   "WHERE r.project = ?1 AND r.qualified_name = ?2 AND r.label = 'Route' "
                   "ORDER BY instr(e.properties, '\"via\":\"proto_') > 0, e.id LIMIT 1");
    if (s) {
        sqlite3_bind_text(s, PAIR_LEN, route_qn.c_str(), CBM_NOT_FOUND, SQLITE_STATIC);
        while (cr_next(pair, s)) {
            hit.route_id = sqlite3_column_int64(s, 0);
            hit.handler.id = sqlite3_column_int64(s, SKIP_ONE);
            hit.handler.name = cr_column_text(s, PAIR_LEN);
            hit.handler.file = cr_column_text(s, CR_COL_3);
        }
    }
    return hit;
}

/* Segment-wise match of a concrete path against a route template path, where a
 * "{...}" segment in the template matches any single non-empty concrete
 * segment. Both inputs are bare paths (no method prefix, no authority).
 * Leading/trailing slashes are insignificant. Returns true on a full match. */
static bool cr_path_matches_template(const char *concrete, const char *templ) {
    const char *c = concrete;
    const char *t = templ;
    while (*c && *t) {
        if (*c == '/') {
            c++;
        }
        if (*t == '/') {
            t++;
        }
        const char *cseg = c;
        while (*c && *c != '/') {
            c++;
        }
        const char *tseg = t;
        while (*t && *t != '/') {
            t++;
        }
        size_t clen = (size_t)(c - cseg);
        size_t tlen = (size_t)(t - tseg);
        bool t_is_param = (tlen >= PAIR_LEN && tseg[0] == '{' && tseg[tlen - 1] == '}');
        if (!t_is_param) {
            if (clen != tlen || strncmp(cseg, tseg, clen) != 0) {
                return false;
            }
        } else if (clen == 0) {
            return false; /* a parameter never matches an empty segment */
        }
    }
    while (*c == '/') {
        c++;
    }
    while (*t == '/') {
        t++;
    }
    return *c == '\0' && *t == '\0';
}

/* Split a "__route__<METHOD>__<path>" QN into method and path. Returns false
 * for any other QN shape. */
static bool cr_split_route_qn(const char *qn, const char **method, size_t *mlen,
                              const char **path) {
    if (!qn || strncmp(qn, "__route__", CR_ROUTE_PREFIX_LEN) != 0) {
        return false;
    }
    const char *rest = qn + CR_ROUTE_PREFIX_LEN;
    const char *sep = strstr(rest, "__");
    if (!sep) {
        return false;
    }
    *method = rest;
    *mlen = (size_t)(sep - rest);
    *path = sep + PAIR_LEN;
    return true;
}

/* Whether a call with `method` ("" when unknown: any) may reach a route
 * registered for rmethod[0..mlen). */
static bool cr_method_accepts(const std::string &method, const char *rmethod, size_t mlen) {
    return method.empty() || method.compare(0, std::string::npos, rmethod, mlen) == 0 ||
           (mlen == CR_ANY_LEN && strncmp(rmethod, "ANY", CR_ANY_LEN) == 0);
}

/* Note the link caller -> handler: forward in the caller's database, reverse
 * in the handler's. */
static void emit_cross_route_bidirectional(cr_pair *pair, const cr_side *src, int64_t caller_id,
                                           int64_t local_route_id, const cr_side *tgt,
                                           const cr_route_hit &hit, const std::string &url_path,
                                           const std::string &method, const char *edge_type) {
    pair->add(src, caller_id, local_route_id, edge_type,
              build_cross_props(tgt->project, hit.handler.name, hit.handler.file, url_path,
                                "url_path", method));
    cr_code caller = lookup_node_info(pair, src, caller_id);
    pair->add(
        tgt, hit.handler.id, hit.route_id, edge_type,
        build_cross_props(src->project, caller.name, caller.file, url_path, "url_path", method));
}

/* A project's handled routes: every Route node with a HANDLES edge, loaded once
 * per project pair instead of one Route scan per call. find_route_handler only
 * ever answers for a Route with a HANDLES edge, so this holds exactly the
 * routes it could return. */
struct cr_handled_routes {
    std::vector<int64_t> ids;
    std::vector<std::string> qns;
};

static cr_handled_routes cr_load_handled_routes(cr_pair *pair, const cr_side *side) {
    cr_handled_routes out;
    sqlite3_stmt *s = cr_prepare(pair, side,
                                 "SELECT DISTINCT r.id, r.qualified_name FROM nodes r "
                                 "JOIN edges e ON e.target_id = r.id AND e.type = 'HANDLES' "
                                 "WHERE r.project = ?1 AND r.label = 'Route' ORDER BY r.id");
    while (s && cr_next(pair, s)) {
        out.ids.push_back(sqlite3_column_int64(s, 0));
        out.qns.push_back(cr_column_text(s, SKIP_ONE));
    }
    return out;
}

/* The canonical path of a call. A Route QN holds a bounded one, so `stored` is
 * what the QN of the same path holds; templates are matched against `whole`: a
 * cut path has lost segments. */
struct cr_call_path {
    std::string stored;
    std::string whole;

    explicit cr_call_path(const std::string &url) {
        const char *path = cr_url_path(url.c_str());
        char buf[CBM_SZ_256]; /* the size the Route builders use */
        stored = cbm_route_canon_path(path, buf, sizeof(buf));
        std::vector<char> all(strlen(path) + PAIR_LEN);
        whole = cbm_route_canon_path(path, all.data(), all.size());
    }
};

/* The first route of `routes` that serves the path with the method, by the same
 * exact-method / ANY / template resolution whichever side asks; NULL if none.
 * A concrete path ("/v2/orders/123") never equals a templated route
 * ("/v2/orders/{}"), hence segment by segment. (#523) */
static const std::string *cr_route_serving(const cr_handled_routes &routes,
                                           const std::string &method, const cr_call_path &path) {
    for (const std::string &qn : routes.qns) {
        const char *rmethod = NULL;
        const char *rpath = NULL;
        size_t mlen = 0;
        if (cr_split_route_qn(qn.c_str(), &rmethod, &mlen, &rpath) &&
            cr_method_accepts(method, rmethod, mlen) &&
            (path.stored == rpath || cr_path_matches_template(path.whole.c_str(), rpath))) {
            return &qn;
        }
    }
    return NULL;
}

static int match_http_routes(cr_pair *pair, const cr_side *src, const cr_side *tgt) {
    const cr_handled_routes remote = cr_load_handled_routes(pair, tgt);
    if (remote.qns.empty()) {
        return 0;
    }
    const cr_handled_routes local = cr_load_handled_routes(pair, src);
    sqlite3_stmt *s = cr_prepare(pair, src,
                                 "SELECT e.source_id, e.target_id, e.properties FROM edges e "
                                 "WHERE e.project = ?1 AND e.type = 'HTTP_CALLS' ORDER BY e.id");
    int count = 0;
    while (s && cr_next(pair, s)) {
        int64_t caller_id = sqlite3_column_int64(s, 0);
        int64_t route_id = sqlite3_column_int64(s, SKIP_ONE);
        const cr_props props((const char *)sqlite3_column_text(s, PAIR_LEN));
        const std::string url_path = props.str("url_path");
        std::string method = props.str("method");
        if (url_path.empty()) {
            continue;
        }
        /* A client edge stored without a method (an older index, or an emitter
         * that did not type it) still names its verb in the callee
         * (`this.http.get`, `api.patch`): infer it, so it binds the server's
         * verb-specific Route rather than only an ANY one (#2768, upstream
         * c548d8e4). */
        if (method.empty()) {
            const std::string callee = props.str("callee");
            const char *m = callee.empty() ? NULL : cbm_service_pattern_http_method(callee.c_str());
            method = m ? m : "";
        }

        /* Authority-stripped and param-canonicalized, so the client's path
         * matches the server's regardless of base URL and placeholder syntax. */
        const cr_call_path path(url_path);
        /* Caller-local floor (upstream #1459): a call the caller's own project
         * serves is an in-project call; another project exposing the same path
         * is no evidence of a cross-service call. "Served" is a HANDLES edge on
         * the Route node the HTTP_CALLS points at, or a local route that
         * answers it: a method-less fetch() points at the ANY node while the
         * local handler sits on the GET node. */
        if (!cr_url_names_remote_host(url_path.c_str()) &&
            (std::find(local.ids.begin(), local.ids.end(), route_id) != local.ids.end() ||
             cr_route_serving(local, method, path))) {
            continue;
        }
        cr_route_hit hit;
        if (!method.empty()) {
            hit = find_route_handler(pair, tgt, "__route__" + method + "__" + path.stored);
        }
        if (hit.handler.id == 0) {
            hit = find_route_handler(pair, tgt, "__route__ANY__" + path.stored);
        }
        if (hit.handler.id == 0) {
            const std::string *qn = cr_route_serving(remote, method, path);
            if (!qn) {
                continue;
            }
            hit = find_route_handler(pair, tgt, *qn);
        }
        if (hit.handler.id == 0) {
            continue;
        }
        emit_cross_route_bidirectional(pair, src, caller_id, route_id, tgt, hit, url_path, method,
                                       "CROSS_HTTP_CALLS");
        count++;
    }
    return count;
}

/* ── Phase B: Async matching ─────────────────────────────────────── */

static int match_async_routes(cr_pair *pair, const cr_side *src, const cr_side *tgt) {
    sqlite3_stmt *s = cr_prepare(pair, src,
                                 "SELECT e.source_id, e.target_id, e.properties FROM edges e "
                                 "WHERE e.project = ?1 AND e.type = 'ASYNC_CALLS' ORDER BY e.id");
    int count = 0;
    while (s && cr_next(pair, s)) {
        const cr_props props((const char *)sqlite3_column_text(s, PAIR_LEN));
        const std::string url_path = props.str("url_path");
        const std::string broker = props.str("broker");
        if (url_path.empty()) {
            continue;
        }
        char route_qn[CBM_ROUTE_QN_SIZE]; /* cut where the Route builders cut it */
        snprintf(route_qn, sizeof(route_qn), "__route__%s__%s",
                 broker.empty() ? "async" : broker.c_str(), url_path.c_str());
        const cr_route_hit hit = find_route_handler(pair, tgt, route_qn);
        if (hit.handler.id == 0) {
            continue;
        }
        pair->add(src, sqlite3_column_int64(s, 0), sqlite3_column_int64(s, SKIP_ONE),
                  "CROSS_ASYNC_CALLS",
                  build_cross_props(tgt->project, hit.handler.name, hit.handler.file, url_path,
                                    "url_path", broker));
        count++;
    }
    return count;
}

/* ── Phase C: Channel matching ───────────────────────────────────── */

/* Link an emitter with the first listener on that channel in the other project. */
static bool try_match_channel_listener(cr_pair *pair, const cr_side *src, const cr_side *tgt,
                                       const std::string &channel_name,
                                       const std::string &transport, int64_t emitter_id,
                                       int64_t channel_id) {
    sqlite3_stmt *s = cr_prepare(pair, tgt,
                                 "SELECT n.id, e.source_id, fn.name, fn.file_path FROM nodes n "
                                 "JOIN edges e ON e.target_id = n.id AND e.type = 'LISTENS_ON' "
                                 "JOIN nodes fn ON fn.id = e.source_id "
                                 "WHERE n.project = ?1 AND n.name = ?2 AND n.label = 'Channel' "
                                 "ORDER BY e.id LIMIT 1");
    if (!s) {
        return false;
    }
    sqlite3_bind_text(s, PAIR_LEN, channel_name.c_str(), CBM_NOT_FOUND, SQLITE_STATIC);
    bool matched = false;
    while (cr_next(pair, s)) {
        /* Forward edge: emitter → local Channel */
        pair->add(src, emitter_id, channel_id, "CROSS_CHANNEL",
                  build_cross_props(tgt->project, cr_column_text(s, PAIR_LEN),
                                    cr_column_text(s, CR_COL_3), channel_name, "channel_name",
                                    transport));
        /* Reverse edge: listener → target Channel */
        const cr_code emitter = lookup_node_info(pair, src, emitter_id);
        pair->add(tgt, sqlite3_column_int64(s, SKIP_ONE), sqlite3_column_int64(s, 0),
                  "CROSS_CHANNEL",
                  build_cross_props(src->project, emitter.name, emitter.file, channel_name,
                                    "channel_name", transport));
        matched = true;
    }
    return matched;
}

static int match_channels(cr_pair *pair, const cr_side *src, const cr_side *tgt) {
    sqlite3_stmt *s = cr_prepare(pair, src,
                                 "SELECT DISTINCT n.id, n.name, n.properties, e.source_id "
                                 "FROM nodes n "
                                 "JOIN edges e ON e.target_id = n.id AND e.type = 'EMITS' "
                                 "WHERE n.project = ?1 AND n.label = 'Channel' "
                                 "ORDER BY n.id, e.source_id");
    int count = 0;
    while (s && cr_next(pair, s)) {
        const cr_props props((const char *)sqlite3_column_text(s, PAIR_LEN));
        if (try_match_channel_listener(pair, src, tgt, cr_column_text(s, SKIP_ONE),
                                       props.str("transport"), sqlite3_column_int64(s, CR_COL_3),
                                       sqlite3_column_int64(s, 0))) {
            count++;
        }
    }
    return count;
}

/* ── Phase D: Generic route-type matcher (gRPC, GraphQL, tRPC) ──── */

/* Match edges of a given type against Route nodes: the edge already points to
 * the local Route, and the other project has one with the same QN. */
static int match_typed_routes(cr_pair *pair, const cr_side *src, const cr_side *tgt,
                              const char *edge_type, const char *svc_key, const char *method_key,
                              const char *cross_edge_type) {
    sqlite3_stmt *s =
        cr_prepare(pair, src,
                   "SELECT e.source_id, e.target_id, e.properties, r.qualified_name FROM edges e "
                   "JOIN nodes r ON r.id = e.target_id "
                   "WHERE e.project = ?1 AND e.type = ?2 ORDER BY e.id");
    if (s) {
        sqlite3_bind_text(s, PAIR_LEN, edge_type, CBM_NOT_FOUND, SQLITE_STATIC);
    }
    int count = 0;
    while (s && cr_next(pair, s)) {
        const cr_props props((const char *)sqlite3_column_text(s, PAIR_LEN));
        const std::string svc = props.str(svc_key);
        if (svc.empty() && props.str(method_key).empty()) {
            continue;
        }
        const cr_route_hit hit = find_route_handler(pair, tgt, cr_column_text(s, CR_COL_3));
        if (hit.handler.id == 0) {
            continue;
        }
        emit_cross_route_bidirectional(pair, src, sqlite3_column_int64(s, 0),
                                       sqlite3_column_int64(s, SKIP_ONE), tgt, hit, svc, svc_key,
                                       cross_edge_type);
        count++;
    }
    return count;
}

/* Match two projects and write their links, in one transaction per database.
 * An edge lives in one database and points both ways, so every kind is matched
 * from either side: a run that starts at the provider or the listener finds the
 * same links as one from the caller, instead of deleting them. A caller's edge
 * lives in exactly one database, so the two directions never count a pair
 * twice. (#523) Both databases commit only once every edge is written: a
 * failure leaves both as they were. */
static bool cr_match_pair(const cr_side *a, const cr_side *b, cbm_cross_repo_result_t *result) {
    /* The same order from both sides, or two runs could wait for each other. */
    if (strcmp(a->project, b->project) > 0) {
        std::swap(a, b);
    }
    if (cbm_store_begin(a->store) != CBM_STORE_OK) {
        return false;
    }
    if (cbm_store_begin(b->store) != CBM_STORE_OK) {
        (void)cbm_store_rollback(a->store);
        return false;
    }
    cr_pair pair;
    cbm_cross_repo_result_t found = *result;
    const cr_side *ways[][PAIR_LEN] = {{a, b}, {b, a}};
    for (const auto &way : ways) {
        const cr_side *src = way[0];
        const cr_side *tgt = way[SKIP_ONE];
        found.http_edges += match_http_routes(&pair, src, tgt);
        found.async_edges += match_async_routes(&pair, src, tgt);
        found.channel_edges += match_channels(&pair, src, tgt);
        found.grpc_edges += match_typed_routes(&pair, src, tgt, "GRPC_CALLS", "service", "method",
                                               "CROSS_GRPC_CALLS");
        found.graphql_edges += match_typed_routes(&pair, src, tgt, "GRAPHQL_CALLS", "operation",
                                                  "operation", "CROSS_GRAPHQL_CALLS");
        found.trpc_edges += match_typed_routes(&pair, src, tgt, "TRPC_CALLS", "procedure",
                                               "procedure", "CROSS_TRPC_CALLS");
    }
    bool ok = cr_pair_write(a, b, pair);
    for (const cr_side *side : {a, b}) {
        ok = ok && cbm_store_commit(side->store) == CBM_STORE_OK;
        if (!ok) {
            (void)cbm_store_rollback(side->store);
        }
    }
    if (ok) {
        *result = found;
    }
    return ok;
}

/* ── Collect target projects ─────────────────────────────────────── */

/* When target_projects = ["*"], scan the cache directory for all .db files. */
static int collect_all_projects(char ***out) {
    const char *dir = cr_cache_dir();
    cbm_dir_t *d = cbm_opendir(dir);
    if (!d) {
        *out = NULL;
        return 0;
    }

    int cap = CR_INIT_CAP;
    int count = 0;
    char **projects = (char **)malloc((size_t)cap * sizeof(char *));

    cbm_dirent_t *ent;
    while ((ent = cbm_readdir(d)) != NULL) {
        /* Internal stores are exact filenames (cbm_is_internal_cache_db).
         * Substring filtering would hide legitimate projects such as
         * orders_config_service or api-wal. */
        if (!cbm_is_project_index_db(ent->name)) {
            continue;
        }
        size_t len = strlen(ent->name);
        if (count >= cap) {
            cap *= PAIR_LEN;
            char **tmp = (char **)realloc(projects, (size_t)cap * sizeof(char *));
            if (!tmp) {
                break;
            }
            projects = tmp;
        }
        /* Strip .db extension */
        projects[count] = (__typeof__(projects[count]))malloc(len - PAIR_LEN);
        memcpy(projects[count], ent->name, len - CR_DB_EXT_LEN);
        projects[count][len - CR_DB_EXT_LEN] = '\0';
        count++;
    }
    cbm_closedir(d);

    *out = projects;
    return count;
}

/* True when `project` is a usable cross-repo input: its store exists, holds
 * that exact project, and carries the schema the read-write open requires.
 * The probe is read-only, so it never creates a ghost .db for a missing
 * project and leaves a pre-#768 store untouched for its reindex. */
static bool cr_project_usable(const char *project) {
    char path[CR_PATH_BUF];
    cr_db_path(project, path, sizeof(path));
    cbm_store_t *store = cbm_store_open_path_query(path);
    if (!store) {
        return false;
    }
    cbm_project_t proj = {};
    bool usable = cbm_store_get_project(store, project, &proj) == CBM_STORE_OK;
    if (usable) {
        cbm_project_free_fields(&proj);
    }
    if (usable && !cbm_store_edges_schema_current(store)) {
        cbm_log_warn("cross_repo.project_unusable", "project", project, "reason",
                     "pre_768_schema_reindex_required");
        usable = false;
    }
    cbm_store_close(store);
    return usable;
}

static void free_project_list(char **projects, int count) {
    for (int i = 0; i < count; i++) {
        free(projects[i]);
    }
    free(projects);
}

/* ── Entry point ─────────────────────────────────────────────────── */

static void (*g_cr_usage_hook)(const char *db_path) = nullptr;

void cbm_cross_repo_set_usage_hook(void (*hook)(const char *db_path)) {
    g_cr_usage_hook = hook;
}

/* A database this pass read and wrote is in use: tell the usage recorder,
 * or a sweep right after could expire it as unused. */
static void cr_note_used(const char *db_path) {
    if (g_cr_usage_hook) {
        g_cr_usage_hook(db_path);
    }
}

cbm_cross_repo_result_t cbm_cross_repo_match(const char *project, const char **target_projects,
                                             int target_count) {
    cbm_cross_repo_result_t result = {0};
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    if (!project || (target_count > 0 && !target_projects)) {
        result.failed = true;
        return result;
    }
    if (!cr_project_usable(project)) {
        result.failed = true;
        return result;
    }

    /* Resolve target projects */
    char **resolved = NULL;
    int resolved_count = 0;
    bool own_list = false;
    bool wildcard =
        target_count == SKIP_ONE && target_projects[0] && strcmp(target_projects[0], "*") == 0;

    if (wildcard) {
        resolved_count = collect_all_projects(&resolved);
        own_list = true;
    } else {
        resolved = (char **)target_projects;
        resolved_count = target_count;
    }

    /* Validate every target before any write. A named target that is missing,
     * holds another project, or carries a pre-#768 schema fails the run here,
     * before the source's existing CROSS_* edges are deleted (upstream #2133).
     * A wildcard skips such a store instead: it is not a usable target, and
     * one legacy index in the cache must not decide the whole run. */
    std::vector<const char *> targets;
    for (int i = 0; i < resolved_count; i++) {
        const char *tgt = resolved[i];
        if (!tgt) {
            result.failed = true;
            break;
        }
        if (strcmp(tgt, project) == 0) {
            continue; /* skip self */
        }
        if (!cr_project_usable(tgt)) {
            if (wildcard) {
                continue;
            }
            result.failed = true;
            break;
        }
        targets.push_back(tgt);
    }
    /* Nothing but the source itself to match against (a self-only list, or
     * ["*"] in a cache holding only the source). Reporting that as success
     * with projects_scanned:0 is indistinguishable from "these services share
     * no routes", and the source's CROSS_* edges would be wiped below with
     * nothing to rebuild them. Fail before any write (upstream #1133). */
    if (!result.failed && targets.empty()) {
        result.failed = true;
        result.no_targets = true;
    }

    /* Open source project store (read-write), under its reader gate for the
     * whole pass, as the targets are: the cache sweep moves a database only
     * with the gate held exclusive, so it cannot trash the source mid-pass
     * and leave the writes going to the renamed file. A move in progress
     * fails the pass like a missing source. A gate that cannot be had at all
     * leaves the open ungated. */
    char src_path[CR_PATH_BUF];
    cr_db_path(project, src_path, sizeof(src_path));
    cbm_db_lease_t *src_gate = NULL;
    cbm_store_t *src_store = NULL;
    if (!result.failed) {
        if (cbm_db_read_gate_acquire(src_path, false, &src_gate) == CBM_INDEX_BUSY) {
            cbm_log_info("cross_repo.skip", "project", project, "reason", "source_gate_busy");
        } else {
            src_store = cbm_store_open_path_existing(src_path);
            if (!src_store) {
                cbm_db_lease_release(src_gate);
                src_gate = NULL;
            }
        }
    }
    if (!src_store) {
        result.failed = true;
        if (own_list) {
            free_project_list(resolved, resolved_count);
        }
        return result;
    }

    cr_note_used(src_path);

    /* Match against each validated target. What the two projects say about each
     * other is replaced only once that target has opened and its links are
     * written, so a target that is busy or gone (a cache sweep moving it)
     * keeps its previous edges instead of losing them unrebuilt. After the
     * loop, links toward projects this run did not target go, as a full clean
     * would have taken them. When no target was matched, nothing is written
     * and the pass fails. */
    const cr_side src = {src_store, project, cbm_store_get_db(src_store)};
    std::vector<std::string> kept_targets;
    for (const char *tgt : targets) {
        kept_targets.emplace_back(tgt);
        char tgt_path[CR_PATH_BUF];
        cr_db_path(tgt, tgt_path, sizeof(tgt_path));

        /* Open target store read-write (for bidirectional edge writes), but
         * only a database that exists, and under its reader gate for as long
         * as the pass uses it. Opened with CREATE and no gate, a target the
         * cache expiry sweep moved to trash mid-pass took edges into the
         * trashed file, and one moved before the open came back as an empty
         * new database, which then made `cache restore` refuse. A gate held
         * exclusive (a move in progress) or a missing target: skip it. A gate
         * that cannot be had at all (read-only cache, no lock file) leaves the
         * open ungated, as for a reader: the sweep cannot take it either. */
        cbm_db_lease_t *gate = NULL;
        int grc = cbm_db_read_gate_acquire(tgt_path, false, &gate);
        if (grc == CBM_INDEX_BUSY) {
            cbm_log_info("cross_repo.skip", "project", tgt, "reason", "target_gate_busy");
            continue;
        }
        cbm_store_t *tgt_store = cbm_store_open_path_existing(tgt_path);
        if (!tgt_store) {
            cbm_db_lease_release(gate);
            continue;
        }
        cr_note_used(tgt_path);
        const cr_side other = {tgt_store, tgt, cbm_store_get_db(tgt_store)};
        if (cr_match_pair(&src, &other, &result)) {
            result.projects_scanned++;
        } else {
            cbm_log_warn("cross_repo.match_failed", "project", project, "target", tgt);
        }

        cbm_store_close(tgt_store);
        cbm_db_lease_release(gate);
    }

    if (result.projects_scanned == 0) {
        result.failed = true; /* no target was matched: nothing written */
    } else if (!cr_forget_all_except(src_store, project, kept_targets)) {
        cbm_log_warn("cross_repo.clean_failed", "project", project);
    }
    cbm_store_close(src_store);
    cbm_db_lease_release(src_gate);

    if (own_list) {
        free_project_list(resolved, resolved_count);
    }

    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    result.elapsed_ms = ((double)(t1.tv_sec - t0.tv_sec) * CR_MS_PER_SEC) +
                        ((double)(t1.tv_nsec - t0.tv_nsec) / CR_NS_PER_MS);

    int total = result.http_edges + result.async_edges + result.channel_edges + result.grpc_edges +
                result.graphql_edges + result.trpc_edges;
    cbm_log_info("cross_repo.done", "project", project, "total", cr_itoa(total));

    return result;
}
