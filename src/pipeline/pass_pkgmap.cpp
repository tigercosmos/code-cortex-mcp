/*
 * pass_pkgmap.c — Generic package/module manifest resolution.
 *
 * Scans discovered files for manifest files (package.json, go.mod, Cargo.toml,
 * pyproject.toml, composer.json, pubspec.yaml, pom.xml, build.gradle, mix.exs,
 * *.gemspec, Package.swift) and builds a hash table mapping bare package
 * specifiers to resolved module QNs. This enables IMPORTS edges for
 * non-relative imports like "@myorg/pkg", "github.com/foo/bar",
 * "use my_crate::foo".
 *
 * Integration: called from parallel extract workers (per-worker local arrays)
 * and merged sequentially before registry build.
 */
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "discover/discover.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/hash_table.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/str_util.h"
#include "foundation/win_utf8.h"
#include "foundation/yaml.h"

#include <yyjson/yyjson.h>

#include <algorithm>
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>
#include <vector>
#include <unordered_map>
#include <utility>
#include <vector>

/* Read an entire file into a malloc'd buffer. Returns NULL on failure. */
static char *pkgmap_read_file(const char *path, int *out_len) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > (long)CBM_SZ_1K * CBM_SZ_1K) { /* 1MB cap for manifests */
        (void)fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)size + SKIP_ONE);
    if (!buf) {
        (void)fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, SKIP_ONE, (size_t)size, f);
    (void)fclose(f);
    buf[nread] = '\0';
    *out_len = (int)nread;
    return buf;
}

/* ── Constants ─────────────────────────────────────────────────── */

enum {
    PKGMAP_INIT_CAP = 16,
    PKGMAP_PATH_BUF = 1024,
    PKGMAP_LINE_BUF = 512,
    PKGMAP_HT_INIT = 64,
    PKGMAP_ITOA_BUF = 16,
    /* Hard ceiling on recursive directory descent. This is the
     * non-negotiable termination guarantee for the manifest walk: even
     * if the filesystem contains directory junctions / symlink cycles
     * (the documented reason the walk was once disabled on Windows),
     * descent stops at this depth so the walk can never hang. 64 is far
     * deeper than any real source tree. */
    PKGMAP_WALK_MAX_DEPTH = 64,
    /* String lengths for manifest parsing (avoid magic numbers in memcmp) */
    TOML_NAME_LEN = 4,      /* strlen("name") */
    TOML_NAME_SP = 5,       /* strlen("name ") */
    TOML_NAME_EQ = 5,       /* strlen("name=") */
    XML_PARENT_OPEN = 8,    /* strlen("<parent>") */
    XML_PARENT_CLOSE = 9,   /* strlen("</parent>") */
    XML_GROUP_OPEN = 9,     /* strlen("<groupId>") */
    XML_ARTIFACT_OPEN = 12, /* strlen("<artifactId>") */
};

/* Thread-local int→string for log key-value pairs */
static const char *pkgmap_itoa(int val) {
    static thread_local char buf[PKGMAP_ITOA_BUF];
    snprintf(buf, sizeof(buf), "%d", val);
    return buf;
}

/* Check if src at position p starts with literal str of known length. */
static bool at_prefix(const char *p, const char *end, const char *prefix, int prefix_len) {
    return p + prefix_len <= end && memcmp(p, prefix, (size_t)prefix_len) == 0;
}

/* ── Per-worker collection ─────────────────────────────────────── */

void cbm_pkg_entries_init(cbm_pkg_entries_t *e) {
    e->items = NULL;
    e->count = 0;
    e->cap = 0;
}

static void pkg_entries_push(cbm_pkg_entries_t *e, char *pkg_name, char *entry_rel) {
    if (e->count >= e->cap) {
        int new_cap = e->cap == 0 ? PKGMAP_INIT_CAP : e->cap * SKIP_ONE * PAIR_LEN;
        cbm_pkg_entry_t *tmp =
            (cbm_pkg_entry_t *)realloc(e->items, new_cap * sizeof(cbm_pkg_entry_t));
        if (!tmp) {
            free(pkg_name);
            free(entry_rel);
            return;
        }
        e->items = tmp;
        e->cap = new_cap;
    }
    e->items[e->count].pkg_name = pkg_name;
    e->items[e->count].entry_rel = entry_rel;
    e->items[e->count].source_rel = NULL;
    e->items[e->count].source_seq = 0;
    e->items[e->count].npm_dependency = false;
    e->count++;
}

/* A registry dependency a package.json declares, recorded by name only:
 * entry_rel stays NULL, so it never becomes an import target. */
static void pkg_entries_push_npm_dependency(cbm_pkg_entries_t *e, const char *name) {
    int before = e->count;
    pkg_entries_push(e, strdup(name), NULL);
    if (e->count > before) {
        e->items[before].npm_dependency = true;
    }
}

void cbm_pkg_entries_free(cbm_pkg_entries_t *e) {
    for (int i = 0; i < e->count; i++) {
        free(e->items[i].pkg_name);
        free(e->items[i].entry_rel);
        free(e->items[i].source_rel);
    }
    free(e->items);
    e->items = NULL;
    e->count = 0;
    e->cap = 0;
}

/* ── Helpers ───────────────────────────────────────────────────── */

/* Get the basename from a relative path. Returns pointer into rel_path. */
static const char *path_basename(const char *rel_path) {
    const char *last = strrchr(rel_path, '/');
    return last ? last + SKIP_ONE : rel_path;
}

/* Get the directory part of a relative path (without trailing slash).
 * Returns heap-allocated string. For "foo.json" returns "". */
static char *path_dirname(const char *rel_path) {
    const char *last = strrchr(rel_path, '/');
    if (!last) {
        return strdup("");
    }
    return cbm_strndup(rel_path, (size_t)(last - rel_path));
}

/* Strip file extension from a path. Returns heap-allocated string.
 * "src/index.ts" → "src/index", "lib/main" → "lib/main" */
static char *strip_extension(const char *path) {
    size_t len = strlen(path);
    for (size_t i = len; i > 0; i--) {
        if (path[i - SKIP_ONE] == '.') {
            return cbm_strndup(path, i - SKIP_ONE);
        }
        if (path[i - SKIP_ONE] == '/') {
            break;
        }
    }
    return strdup(path);
}

/* Join directory + relative entry path, normalize.
 * "packages/foo" + "src/index.ts" → "packages/foo/src/index" (stripped ext) */
static char *join_and_strip(const char *dir, const char *entry) {
    if (!entry || entry[0] == '\0') {
        return NULL;
    }
    /* Skip leading ./ from entry */
    if (entry[0] == '.' && entry[SKIP_ONE] == '/') {
        entry += PAIR_LEN;
    }
    char buf[PKGMAP_PATH_BUF];
    if (dir[0] == '\0') {
        snprintf(buf, sizeof(buf), "%s", entry);
    } else {
        snprintf(buf, sizeof(buf), "%s/%s", dir, entry);
    }
    return strip_extension(buf);
}

/* Check if a string ends with a suffix. */
static bool ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (suflen > slen) {
        return false;
    }
    return strcmp(s + slen - suflen, suffix) == 0;
}

/* Find a line starting with a prefix in source. Returns pointer to first char
 * after prefix, or NULL. Handles leading whitespace. */
static const char *find_line_value(const char *src, int src_len, const char *prefix) {
    size_t plen = strlen(prefix);
    const char *p = src;
    const char *end = src + src_len;
    while (p < end) {
        /* Skip leading whitespace */
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p + plen <= end && memcmp(p, prefix, plen) == 0) {
            return p + plen;
        }
        /* Skip to next line */
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++; /* skip \n */
        }
    }
    return NULL;
}

/* Extract a quoted string value from position. Handles both "..." and '...'
 * Returns heap-allocated string, or NULL. */
static char *extract_quoted(const char *p, const char *end) {
    /* Skip whitespace and = sign */
    while (p < end && (*p == ' ' || *p == '\t' || *p == '=')) {
        p++;
    }
    if (p >= end) {
        return NULL;
    }
    char quote = *p;
    if (quote != '"' && quote != '\'') {
        return NULL;
    }
    p++;
    const char *start = p;
    while (p < end && *p != quote && *p != '\n') {
        p++;
    }
    if (p >= end || *p != quote) {
        return NULL;
    }
    return cbm_strndup(start, (size_t)(p - start));
}

/* ── Language-specific manifest parsers ────────────────────────── */

/* Resolve JS/TS entry point from exports["."] object. */
static const char *resolve_exports_dot(yyjson_val *dot) {
    if (yyjson_is_str(dot)) {
        return yyjson_get_str(dot);
    }
    if (!yyjson_is_obj(dot)) {
        return NULL;
    }
    static const char *keys[] = {"import", "default", "require"};
    for (int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        yyjson_val *v = yyjson_obj_get(dot, keys[i]);
        if (yyjson_is_str(v)) {
            return yyjson_get_str(v);
        }
    }
    return NULL;
}

/* Resolve JS/TS entry point from package.json root. */
static const char *resolve_pkg_entry(yyjson_val *root) {
    yyjson_val *exports = yyjson_obj_get(root, "exports");
    if (yyjson_is_obj(exports)) {
        const char *e = resolve_exports_dot(yyjson_obj_get(exports, "."));
        if (e) {
            return e;
        }
    }
    static const char *fallback_keys[] = {"main", "module"};
    for (int i = 0; i < (int)(sizeof(fallback_keys) / sizeof(fallback_keys[0])); i++) {
        yyjson_val *v = yyjson_obj_get(root, fallback_keys[i]);
        if (yyjson_is_str(v)) {
            return yyjson_get_str(v);
        }
    }
    return "src/index.ts"; /* last resort default */
}

/* A dependency version that points into the tree (`workspace:*`,
 * `file:../x`, `link:`, `portal:`) names a local package, not a registry one. */
static bool npm_version_is_local(const char *version) {
    static const char *const local[] = {"workspace:", "file:", "link:", "portal:"};
    for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++) {
        if (strncmp(version, local[i], strlen(local[i])) == 0) {
            return true;
        }
    }
    return false;
}

/* The registry dependencies of one package.json: every section a module
 * import can resolve from. */
static void push_npm_dependencies(yyjson_val *root, cbm_pkg_entries_t *entries) {
    static const char *const sections[] = {"dependencies", "devDependencies", "peerDependencies",
                                           "optionalDependencies"};
    for (size_t s = 0; s < sizeof(sections) / sizeof(sections[0]); s++) {
        yyjson_val *deps = yyjson_obj_get(root, sections[s]);
        if (!yyjson_is_obj(deps)) {
            continue;
        }
        size_t idx;
        size_t max;
        yyjson_val *key;
        yyjson_val *val;
        yyjson_obj_foreach(deps, idx, max, key, val) {
            const char *name = yyjson_get_str(key);
            const char *version = yyjson_get_str(val);
            if (name && name[0] && version && !npm_version_is_local(version)) {
                pkg_entries_push_npm_dependency(entries, name);
            }
        }
    }
}

/* JS/TS: package.json — name + entry point resolution, and the names of its
 * registry dependencies (a manifest without a name still declares those). */
static void parse_package_json(const char *source, int source_len, const char *rel_path,
                               cbm_pkg_entries_t *entries) {
    yyjson_doc *doc = yyjson_read(source, (size_t)source_len, 0);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    yyjson_val *name_val = yyjson_obj_get(root, "name");
    const char *name = yyjson_is_str(name_val) ? yyjson_get_str(name_val) : NULL;
    const char *entry = name && name[0] ? resolve_pkg_entry(root) : NULL;
    if (entry) {
        char *dir = path_dirname(rel_path);
        char *resolved = join_and_strip(dir, entry);
        if (resolved) {
            pkg_entries_push(entries, strdup(name), resolved);
        }
        free(dir);
    }
    push_npm_dependencies(root, entries);

    yyjson_doc_free(doc);
}

/* Go: go.mod — module directive */
static void parse_go_mod(const char *source, int source_len, const char *rel_path,
                         cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    const char *val = find_line_value(source, source_len, "module ");
    if (!val) {
        return;
    }
    /* Extract module path (rest of line, trimmed) */
    while (val < end && (*val == ' ' || *val == '\t')) {
        val++;
    }
    const char *start = val;
    while (val < end && *val != '\n' && *val != '\r' && *val != ' ') {
        val++;
    }
    if (val <= start) {
        return;
    }
    char *module_path = cbm_strndup(start, (size_t)(val - start));
    char *dir = path_dirname(rel_path);

    /* The module path maps to the directory containing go.mod.
     * For "." dir, use empty string. */
    pkg_entries_push(entries, module_path, strdup(dir));
    free(dir);
}

/* Extract "name" value from a TOML section. Scans from section_start until
 * the next [...] header or EOF. Returns heap string or NULL. */
static char *toml_extract_name(const char *section_start, const char *end) {
    const char *p = section_start;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p < end && *p == '[') {
            break;
        }
        if (at_prefix(p, end, "name ", TOML_NAME_SP)) {
            return extract_quoted(p + TOML_NAME_SP, end);
        }
        if (at_prefix(p, end, "name=", TOML_NAME_EQ)) {
            return extract_quoted(p + TOML_NAME_EQ, end);
        }
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++;
        }
    }
    return NULL;
}

/* Build entry path: dir/suffix or just suffix if dir is empty. */
static char *build_entry_path(const char *rel_path, const char *suffix) {
    char *dir = path_dirname(rel_path);
    char buf[PKGMAP_PATH_BUF];
    snprintf(buf, sizeof(buf), "%s%s%s", dir[0] ? dir : "", dir[0] ? "/" : "", suffix);
    free(dir);
    return strdup(buf);
}

/* Library crates are also recorded under the name Rust code writes for them, each
 * under this prefix: a path `foo_bar::x` names the package `foo-bar`, or the
 * `[lib] name` of any package. No module specifier starts with a control byte,
 * so such a key never answers another language's lookup (an npm package can
 * share the crate's name); only rust_member_root reads them. */
static const char PKGMAP_RUST_CRATE_KEY[] = "\x01rust-crate:";

/* The quoted value of `key` in the TOML section that starts at `section`, or
 * NULL. Heap string. */
static char *toml_section_string(const char *section, const char *end, const char *key) {
    const size_t key_len = strlen(key);
    for (const char *p = section; p && p < end;) {
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p < end && *p == '[') {
            return NULL;
        }
        if ((size_t)(end - p) > key_len && memcmp(p, key, key_len) == 0 &&
            (p[key_len] == ' ' || p[key_len] == '\t' || p[key_len] == '=')) {
            return extract_quoted(p + key_len, end);
        }
        p = (const char *)memchr(p, '\n', (size_t)(end - p));
        p = p ? p + SKIP_ONE : end;
    }
    return NULL;
}

/* Rust: Cargo.toml — [package] name, and the crate name of its library. */
static void parse_cargo_toml(const char *source, int source_len, const char *rel_path,
                             cbm_pkg_entries_t *entries) {
    const char *section = find_line_value(source, source_len, "[package]");
    if (!section) {
        return;
    }
    const char *end = source + source_len;
    char *name = toml_extract_name(section, end);
    if (!name) {
        return;
    }
    const char *lib = find_line_value(source, source_len, "[lib]");
    char *lib_name = lib ? toml_section_string(lib, end, "name") : NULL;
    char *lib_path = lib ? toml_section_string(lib, end, "path") : NULL;
    char crate[PKGMAP_PATH_BUF];
    int n =
        snprintf(crate, sizeof(crate), "%s%s", PKGMAP_RUST_CRATE_KEY, lib_name ? lib_name : name);
    if (n > 0 && (size_t)n < sizeof(crate)) {
        std::replace(crate + sizeof(PKGMAP_RUST_CRATE_KEY) - SKIP_ONE, crate + n, '-', '_');
        char *lib_entry = NULL;
        if (lib_path && ends_with(lib_path, ".rs")) {
            char *file = build_entry_path(rel_path, lib_path);
            lib_entry = file ? strip_extension(file) : NULL;
            free(file);
        } else {
            lib_entry = build_entry_path(rel_path, "src/lib");
        }
        pkg_entries_push(entries, strdup(crate), lib_entry);
    }
    free(lib_name);
    free(lib_path);
    pkg_entries_push(entries, name, build_entry_path(rel_path, "src/lib"));
}

/* Python: pyproject.toml — [project] name */
/* Normalize Python package name: hyphens → underscores (PEP 503). */
static void py_normalize_name(char *name) {
    for (char *c = name; *c; c++) {
        if (*c == '-') {
            *c = '_';
        }
    }
}

static void parse_pyproject_toml(const char *source, int source_len, const char *rel_path,
                                 cbm_pkg_entries_t *entries) {
    const char *section = find_line_value(source, source_len, "[project]");
    if (!section) {
        return;
    }
    char *name = toml_extract_name(section, source + source_len);
    if (!name) {
        return;
    }
    py_normalize_name(name);

    /* Register src/<name>/__init__ as primary entry */
    char suffix[PKGMAP_PATH_BUF];
    snprintf(suffix, sizeof(suffix), "src/%s/__init__", name);
    char *entry = build_entry_path(rel_path, suffix);
    char *name_copy = strdup(name);
    pkg_entries_push(entries, name, entry);

    /* Also register <name>/__init__ as alternative (no src/ prefix) */
    char *alt_entry = NULL;
    if (name_copy) {
        snprintf(suffix, sizeof(suffix), "%s/__init__", name_copy);
        alt_entry = build_entry_path(rel_path, suffix);
    }

    if (name_copy && alt_entry) {
        pkg_entries_push(entries, name_copy, alt_entry);
    } else {
        free(name_copy);
        free(alt_entry);
    }
}

/* Extract PSR-4 autoload entries from composer.json root. */
static void extract_psr4(yyjson_val *root, const char *dir, cbm_pkg_entries_t *entries) {
    yyjson_val *autoload = yyjson_obj_get(root, "autoload");
    if (!yyjson_is_obj(autoload)) {
        return;
    }
    yyjson_val *psr4 = yyjson_obj_get(autoload, "psr-4");
    if (!yyjson_is_obj(psr4)) {
        return;
    }
    yyjson_val *key = NULL;
    yyjson_obj_iter iter = yyjson_obj_iter_with(psr4);
    while ((key = yyjson_obj_iter_next(&iter)) != NULL) {
        yyjson_val *val = yyjson_obj_iter_get_val(key);
        if (!yyjson_is_str(key) || !yyjson_is_str(val)) {
            continue;
        }
        const char *ns_prefix = yyjson_get_str(key);
        const char *ns_dir = yyjson_get_str(val);
        char ns_entry[PKGMAP_PATH_BUF];
        if (dir[0]) {
            snprintf(ns_entry, sizeof(ns_entry), "%s/%s", dir, ns_dir);
        } else {
            snprintf(ns_entry, sizeof(ns_entry), "%s", ns_dir);
        }
        size_t nelen = strlen(ns_entry);
        if (nelen > 0 && ns_entry[nelen - SKIP_ONE] == '/') {
            ns_entry[nelen - SKIP_ONE] = '\0';
        }
        pkg_entries_push(entries, strdup(ns_prefix), strdup(ns_entry));
    }
}

/* PHP: composer.json — name + PSR-4 autoload */
static void parse_composer_json(const char *source, int source_len, const char *rel_path,
                                cbm_pkg_entries_t *entries) {
    yyjson_doc *doc = yyjson_read(source, (size_t)source_len, 0);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    char *dir = path_dirname(rel_path);

    /* Register package name → directory */
    yyjson_val *name_val = yyjson_obj_get(root, "name");
    if (yyjson_is_str(name_val)) {
        const char *name = yyjson_get_str(name_val);
        if (name && name[0] != '\0') {
            pkg_entries_push(entries, strdup(name), strdup(dir));
        }
    }

    extract_psr4(root, dir, entries);

    free(dir);
    yyjson_doc_free(doc);
}

/* Dart: pubspec.yaml — name */
static void parse_pubspec_yaml(const char *source, int source_len, const char *rel_path,
                               cbm_pkg_entries_t *entries) {
    cbm_yaml_node_t *root = cbm_yaml_parse(source, source_len);
    if (!root) {
        return;
    }
    const char *name = cbm_yaml_get_str(root, "name");
    if (name && name[0] != '\0') {
        char *dir = path_dirname(rel_path);
        char entry[PKGMAP_PATH_BUF];
        snprintf(entry, sizeof(entry), "%s%slib", dir[0] ? dir : "", dir[0] ? "/" : "");
        pkg_entries_push(entries, strdup(name), strdup(entry));
        free(dir);
    }
    cbm_yaml_free(root);
}

/* Extract text content of an XML tag at position p. Returns heap string or NULL.
 * p must point to the char after the opening tag's '>'. */
static char *xml_tag_content(const char *p, const char *end) {
    const char *s = p;
    while (p < end && *p != '<') {
        p++;
    }
    if (p <= s) {
        return NULL;
    }
    return cbm_strndup(s, (size_t)(p - s));
}

/* Java: pom.xml — <groupId> + <artifactId> */
/* Scan pom.xml for a top-level XML tag (outside <parent>). Returns heap string or NULL. */
static char *pom_find_tag(const char *source, const char *end, const char *tag, int tag_len) {
    const char *p = source;
    bool in_parent = false;
    while (p < end) {
        if (at_prefix(p, end, "<parent>", XML_PARENT_OPEN)) {
            in_parent = true;
        }
        if (at_prefix(p, end, "</parent>", XML_PARENT_CLOSE)) {
            in_parent = false;
        }
        if (!in_parent && at_prefix(p, end, tag, tag_len)) {
            return xml_tag_content(p + tag_len, end);
        }
        p++;
    }
    return NULL;
}

static void parse_pom_xml(const char *source, int source_len, const char *rel_path,
                          cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    char *group_id = pom_find_tag(source, end, "<groupId>", XML_GROUP_OPEN);
    char *artifact_id = pom_find_tag(source, end, "<artifactId>", XML_ARTIFACT_OPEN);

    if (group_id && artifact_id) {
        /* Map: "com.myorg.myapp" → src/main/java directory */
        char pkg_name[PKGMAP_PATH_BUF];
        snprintf(pkg_name, sizeof(pkg_name), "%s.%s", group_id, artifact_id);
        char *dir = path_dirname(rel_path);
        char entry[PKGMAP_PATH_BUF];
        snprintf(entry, sizeof(entry), "%s%ssrc/main/java", dir[0] ? dir : "", dir[0] ? "/" : "");
        pkg_entries_push(entries, strdup(pkg_name), strdup(entry));

        /* Also register just the groupId for package-level imports */
        char grp_entry[PKGMAP_PATH_BUF];
        snprintf(grp_entry, sizeof(grp_entry), "%s%ssrc/main/java", dir[0] ? dir : "",
                 dir[0] ? "/" : "");
        pkg_entries_push(entries, strdup(group_id), strdup(grp_entry));
        free(dir);
    }

    free(group_id);
    free(artifact_id);
}

/* Gradle: build.gradle / build.gradle.kts — group = '...' */
static void parse_build_gradle(const char *source, int source_len, const char *rel_path,
                               cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    /* Look for group = '...' or group '...' or group = "..." */
    const char *val = find_line_value(source, source_len, "group");
    if (!val) {
        return;
    }
    char *group = extract_quoted(val, end);
    if (!group) {
        return;
    }
    char *dir = path_dirname(rel_path);
    /* Check for src/main/java or src/main/kotlin */
    char entry[PKGMAP_PATH_BUF];
    snprintf(entry, sizeof(entry), "%s%ssrc/main/java", dir[0] ? dir : "", dir[0] ? "/" : "");
    pkg_entries_push(entries, group, strdup(entry));
    free(dir);
}

/* Elixir: mix.exs — app: :name */
static void parse_mix_exs(const char *source, int source_len, const char *rel_path,
                          cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    /* Look for app: :app_name */
    const char *val = find_line_value(source, source_len, "app:");
    if (!val) {
        return;
    }
    while (val < end && (*val == ' ' || *val == '\t')) {
        val++;
    }
    if (val >= end || *val != ':') {
        return;
    }
    val++; /* skip : */
    const char *start = val;
    while (val < end && *val != ',' && *val != '\n' && *val != ' ' && *val != ')') {
        val++;
    }
    if (val <= start) {
        return;
    }
    char *app_name = cbm_strndup(start, (size_t)(val - start));
    char *dir = path_dirname(rel_path);
    char entry[PKGMAP_PATH_BUF];
    snprintf(entry, sizeof(entry), "%s%slib/%s", dir[0] ? dir : "", dir[0] ? "/" : "", app_name);
    /* Register with colon prefix as Elixir uses :atom syntax */
    char atom_name[PKGMAP_PATH_BUF];
    snprintf(atom_name, sizeof(atom_name), "%s", app_name);
    pkg_entries_push(entries, strdup(atom_name), strdup(entry));
    free(app_name);
    free(dir);
}

/* Ruby: *.gemspec — spec.name = '...' */
static void parse_gemspec(const char *source, int source_len, const char *rel_path,
                          cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    /* Try spec.name, s.name, gem.name patterns */
    static const char *patterns[] = {".name", NULL};
    for (int i = 0; patterns[i]; i++) {
        const char *p = source;
        while (p < end) {
            const char *found = strstr(p, patterns[i]);
            if (!found || found >= end) {
                break;
            }
            char *name = extract_quoted(found + strlen(patterns[i]), end);
            if (name) {
                char *dir = path_dirname(rel_path);
                char entry[PKGMAP_PATH_BUF];
                snprintf(entry, sizeof(entry), "%s%slib/%s", dir[0] ? dir : "", dir[0] ? "/" : "",
                         name);
                pkg_entries_push(entries, name, strdup(entry));
                free(dir);
                return;
            }
            p = found + SKIP_ONE;
        }
    }
}

/* Swift: Package.swift — SwiftPM manifest.
 *
 * Package.swift is executable Swift, not declarative, so this is a
 * hand-rolled literal pattern-extractor (same spirit as parse_cargo_toml),
 * not a Swift evaluator: it locates `.target(...)` call expressions via a
 * comment/string-aware token scan and pulls only their quoted-string-literal
 * `name:` / `path:` arguments. Anything computed or concatenated is
 * skipped, not guessed — fail-closed, like every other parser here.
 *
 * Only a manifest's OWN `.target(...)` declarations self-register — never
 * `.library(...)` products (a product name is not generally an importable
 * module: SwiftPM lets it alias multiple targets, or none sharing its
 * name), and never `.package(url:)` / `.package(path:)` dependencies or
 * target-to-target dependency references. A dependency resolves because
 * the DEPENDENCY's own Package.swift registers itself when the repo-wide
 * manifest walk (cbm_pkgmap_scan_repo) reaches it, exactly like a JS
 * workspace sibling's package.json.
 *
 * Deliberately out of scope: evaluating `#if`/`#endif`
 * conditional-compilation blocks. A `.target(...)` inside one is scanned
 * like any other — teaching the extractor which platform conditions are
 * "active" would need a Swift semantic tier. */

/* One step of comment/string-aware scanning, shared by swift_find_code_token
 * and swift_match_paren below. If `*pp` sits inside, or is entering, a `//`
 * line comment, a nesting-aware slash-star block comment (continued across
 * calls via `*block_depth`), or a "..." string literal (escape aware,
 * tracked via `*in_str`), advances `*pp` past that one step and returns
 * true. Otherwise leaves `*pp` untouched and returns false, so the caller
 * handles the "real code" character itself (paren tracking, needle
 * matching, ...). */
static bool swift_skip_comment_or_string(const char **pp, const char *end, int *block_depth,
                                         bool *in_str) {
    const char *p = *pp;
    if (*block_depth > 0) {
        if (p + SKIP_ONE < end && p[0] == '/' && p[SKIP_ONE] == '*') {
            (*block_depth)++;
            *pp = p + PAIR_LEN;
        } else if (p + SKIP_ONE < end && p[0] == '*' && p[SKIP_ONE] == '/') {
            (*block_depth)--;
            *pp = p + PAIR_LEN;
        } else {
            *pp = p + SKIP_ONE;
        }
        return true;
    }
    if (*in_str) {
        if (*p == '\\' && p + SKIP_ONE < end) {
            *pp = p + PAIR_LEN;
        } else {
            if (*p == '"') {
                *in_str = false;
            }
            *pp = p + SKIP_ONE;
        }
        return true;
    }
    if (p + SKIP_ONE < end && p[0] == '/' && p[SKIP_ONE] == '/') {
        while (p < end && *p != '\n') {
            p++;
        }
        *pp = p;
        return true;
    }
    if (p + SKIP_ONE < end && p[0] == '/' && p[SKIP_ONE] == '*') {
        *block_depth = SKIP_ONE;
        *pp = p + PAIR_LEN;
        return true;
    }
    if (*p == '"') {
        *in_str = true;
        *pp = p + SKIP_ONE;
        return true;
    }
    return false;
}

/* Scans [start, end) for the next occurrence of `needle` that is not inside
 * a `//` line comment, a nesting-aware slash-star block comment, or a "..."
 * string literal (backslash-escapes honored). This is the single source of
 * truth for "real code" scanning below — a `.target(`, `name:`, or `path:`
 * spelled inside a comment or a string constant must never be mistaken for
 * a live declaration. Returns a pointer to the match, or NULL. */
static const char *swift_find_code_token(const char *start, const char *end, const char *needle) {
    size_t nlen = strlen(needle);
    int block_depth = 0;
    bool in_str = false;
    const char *p = start;
    while (p < end) {
        if (swift_skip_comment_or_string(&p, end, &block_depth, &in_str)) {
            continue;
        }
        if ((size_t)(end - p) >= nlen && memcmp(p, needle, nlen) == 0) {
            return p;
        }
        p++;
    }
    return NULL;
}

/* Find the matching ')' for the '(' at `open`, scanning forward to `end`.
 * Delegates comment/string spans to swift_skip_comment_or_string — matching
 * swift_find_code_token — so a ')', '(', or comment delimiter inside a
 * quoted argument value or a comment never perturbs the depth count.
 * Returns NULL for an unbalanced/unterminated call — the caller treats
 * that span as unparseable and skips it (fail-closed). */
static const char *swift_match_paren(const char *open, const char *end) {
    int depth = 0;
    int block_depth = 0;
    bool in_str = false;
    const char *p = open;
    while (p < end) {
        if (swift_skip_comment_or_string(&p, end, &block_depth, &in_str)) {
            continue;
        }
        if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            depth--;
            if (depth == 0) {
                return p;
            }
        }
        p++;
    }
    return NULL;
}

/* Extract a bare double-quoted string-literal value at `p` (after skipping
 * leading whitespace and honoring backslash-escapes inside the literal),
 * requiring the closing quote be immediately followed by a comma, or by
 * `end` — rejects `name: "Foo" + suffix`-style concatenation, which a plain
 * quote-scan alone cannot tell apart from a true literal. Every caller here
 * passes the enclosing call's own closing ')' position as `end`, so landing
 * exactly on it after the closing quote correctly means "immediately
 * followed by the close-paren", not just "ran off the end of the buffer".
 * Returns heap string, or NULL (fail-closed). */
static char *swift_quoted_literal(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p >= end || *p != '"') {
        return NULL;
    }
    p++;
    const char *start = p;
    while (p < end && *p != '"' && *p != '\n') {
        if (*p == '\\' && p + SKIP_ONE < end) {
            p += PAIR_LEN;
            continue;
        }
        p++;
    }
    if (p >= end || *p != '"') {
        return NULL;
    }
    char *value = cbm_strndup(start, (size_t)(p - start));
    p++; /* past closing quote */
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p >= end || *p == ',') {
        return value;
    }
    free(value);
    return NULL;
}

/* Search [start, end) for `needle` via swift_find_code_token (skipping
 * comments/strings), then extract the bare quoted-literal argument
 * immediately following it via swift_quoted_literal. Bounded to `end` so a
 * match can never leak past the enclosing call's own argument list into a
 * later, unrelated declaration. When `out_found` is non-NULL, it is set to
 * whether `needle` was located at all — independent of whether its value
 * parsed as a bare literal — so callers can tell "argument absent" (fine,
 * apply a default) apart from "argument present but not a literal"
 * (unknowable, fail closed). Returns heap string or NULL. */
static char *swift_extract_after(const char *start, const char *end, const char *needle,
                                 bool *out_found) {
    if (out_found) {
        *out_found = false;
    }
    const char *hit = swift_find_code_token(start, end, needle);
    if (!hit) {
        return NULL;
    }
    if (out_found) {
        *out_found = true;
    }
    return swift_quoted_literal(hit + strlen(needle), end);
}

/* Register `target_name` → its resolved source directory: the literal
 * `path:` argument the target declared, if any, else the conventional
 * `Sources/<target_name>` (fixed-convention, same approach parse_cargo_toml
 * takes for `src/lib`). `literal_path` is borrowed; caller retains
 * ownership. */
static void swift_register_target(const char *rel_path, const char *target_name,
                                  const char *literal_path, cbm_pkg_entries_t *entries) {
    if (!target_name || !target_name[0]) {
        return;
    }
    char suffix_buf[PKGMAP_PATH_BUF];
    const char *suffix = NULL;
    if (literal_path && literal_path[0]) {
        suffix = literal_path;
    } else {
        snprintf(suffix_buf, sizeof(suffix_buf), "Sources/%s", target_name);
        suffix = suffix_buf;
    }
    char *entry = build_entry_path(rel_path, suffix);
    if (entry) {
        pkg_entries_push(entries, strdup(target_name), entry);
    }
}

/* Scan for `.target(name: "Foo", ...)` declarations, skipping any
 * `.target(` spelling that falls inside a comment or string literal.
 * Non-overlapping: the scan resumes AFTER each matched close paren, so a
 * `dependencies: [.target(name: "Bar")]` reference nested inside Foo's own
 * argument list is never re-visited as a second top-level target.
 *
 * A target with a `path:` argument that isn't a bare literal (computed,
 * concatenated, ...) is skipped entirely, even though its `name:` may be a
 * valid literal: SwiftPM would use the computed path, not the
 * `Sources/<name>` convention, and guessing that convention anyway would
 * mint a location that is not just unconfirmed but actively likely wrong. */
static void swift_scan_targets(const char *source, const char *end, const char *rel_path,
                               cbm_pkg_entries_t *entries) {
    static const char prefix[] = ".target(";
    const char *cursor = source;
    while (cursor < end) {
        const char *hit = swift_find_code_token(cursor, end, prefix);
        if (!hit) {
            return;
        }
        const char *open = hit + strlen(prefix) - SKIP_ONE;
        const char *close = swift_match_paren(open, end);
        if (!close) {
            return; /* unbalanced — nothing further here is trustworthy */
        }
        char *name = swift_extract_after(open, close, "name:", NULL);
        if (name) {
            bool path_present = false;
            char *literal_path = swift_extract_after(open, close, "path:", &path_present);
            if (literal_path || !path_present) {
                swift_register_target(rel_path, name, literal_path, entries);
            }
            free(literal_path);
            free(name);
        }
        cursor = close + SKIP_ONE;
    }
}

/* SwiftPM: Package.swift — targets → Sources/<name> (or their literal
 * `path:`). Products deliberately do not self-register: see the block
 * comment above swift_skip_comment_or_string. */
static void parse_package_swift(const char *source, int source_len, const char *rel_path,
                                cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    swift_scan_targets(source, end, rel_path, entries);
}

/* ── Public: manifest detection + parsing ──────────────────────── */

static bool pkgmap_parse_by_basename(const char *basename, const char *rel_path, const char *source,
                                     int source_len, cbm_pkg_entries_t *entries) {
    if (!basename || !source || source_len <= 0) {
        return false;
    }

    if (strcmp(basename, "package.json") == 0) {
        parse_package_json(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "go.mod") == 0) {
        parse_go_mod(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "Cargo.toml") == 0) {
        parse_cargo_toml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "pyproject.toml") == 0) {
        parse_pyproject_toml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "composer.json") == 0) {
        parse_composer_json(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "pubspec.yaml") == 0) {
        parse_pubspec_yaml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "pom.xml") == 0) {
        parse_pom_xml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "build.gradle") == 0 || strcmp(basename, "build.gradle.kts") == 0) {
        parse_build_gradle(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "mix.exs") == 0) {
        parse_mix_exs(source, source_len, rel_path, entries);
        return true;
    }
    if (ends_with(basename, ".gemspec")) {
        parse_gemspec(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "Package.swift") == 0) {
        parse_package_swift(source, source_len, rel_path, entries);
        return true;
    }
    return false;
}

/* Parse one manifest and stamp what it yielded with where it came from. The
 * merge orders manifests by that, and keeps one manifest's entries in the order
 * its parser pushed them (a pyproject.toml pushes src/<name> before <name>). */
bool cbm_pkgmap_try_parse(const char *basename, const char *rel_path, const char *source,
                          int source_len, cbm_pkg_entries_t *entries) {
    int before = entries ? entries->count : 0;
    if (!pkgmap_parse_by_basename(basename, rel_path, source, source_len, entries)) {
        return false;
    }
    for (int i = before; rel_path && i < entries->count; i++) {
        entries->items[i].source_rel = strdup(rel_path);
        entries->items[i].source_seq = i - before;
    }
    return true;
}

/* ── Merge: per-worker entries → hash table ────────────────────── */

/* How far below the repository root a path sits: 0 for the root itself. */
static int pkgmap_entry_depth(const char *rel) {
    if (!rel[0] || strcmp(rel, ".") == 0) {
        return 0;
    }
    int depth = SKIP_ONE;
    for (const char *p = rel; *p; p++) {
        if (*p == '/') {
            depth++;
        }
    }
    return depth;
}

/* Merge order: by package name, then the manifest nearest the repository root,
 * then by manifest path, then the order in which that manifest's parser pushed
 * its entries. Two manifests can declare one package name (a repository's
 * go.mod and a test fixture's copy of it), and which worker parsed which is
 * thread scheduling. Ordering the manifests here makes the winner a property of
 * the repository, not of the run. One manifest's own entries keep their order:
 * its parser puts the preferred candidate first. An entry no manifest stamped
 * is ordered by its own path. */
static int pkgmap_candidate_cmp(const void *lhs, const void *rhs) {
    const cbm_pkg_entry_t *a = *(const cbm_pkg_entry_t *const *)lhs;
    const cbm_pkg_entry_t *b = *(const cbm_pkg_entry_t *const *)rhs;
    int by_name = strcmp(a->pkg_name, b->pkg_name);
    if (by_name != 0) {
        return by_name;
    }
    const char *from_a = a->source_rel ? a->source_rel : a->entry_rel;
    const char *from_b = b->source_rel ? b->source_rel : b->entry_rel;
    int depth_a = pkgmap_entry_depth(from_a);
    int depth_b = pkgmap_entry_depth(from_b);
    if (depth_a != depth_b) {
        return depth_a < depth_b ? -SKIP_ONE : SKIP_ONE;
    }
    int by_source = strcmp(from_a, from_b);
    if (by_source != 0) {
        return by_source;
    }
    if (a->source_seq != b->source_seq) {
        return a->source_seq < b->source_seq ? -SKIP_ONE : SKIP_ONE;
    }
    return strcmp(a->entry_rel, b->entry_rel);
}

/* The package map also records the names of the registry dependencies that
 * package.json files declare, each under this prefix. No module specifier or
 * package name starts with a control byte, so such a key never answers a
 * module lookup; only pkgmap_declares_npm_dependency reads them. Every such
 * entry shares one static value (pkgmap_free_entry tells them apart by the
 * prefix). */
static const char PKGMAP_NPM_DEPENDENCY_KEY[] = "\x01npm-dependency:";
static char pkgmap_npm_dependency_value[] = "";

static bool pkgmap_is_npm_dependency_key(const char *key) {
    return strncmp(key, PKGMAP_NPM_DEPENDENCY_KEY, sizeof(PKGMAP_NPM_DEPENDENCY_KEY) - SKIP_ONE) ==
           0;
}

/* Record every declared registry dependency once. Returns how many. */
static int pkgmap_add_npm_dependencies(CBMHashTable *map, const cbm_pkg_entries_t *worker_entries,
                                       int worker_count) {
    int added = 0;
    for (int w = 0; w < worker_count; w++) {
        const cbm_pkg_entries_t *we = &worker_entries[w];
        for (int i = 0; i < we->count; i++) {
            const cbm_pkg_entry_t *entry = &we->items[i];
            if (!entry->npm_dependency || !entry->pkg_name) {
                continue;
            }
            size_t len = sizeof(PKGMAP_NPM_DEPENDENCY_KEY) + strlen(entry->pkg_name);
            char *key = (char *)malloc(len);
            if (!key) {
                continue;
            }
            snprintf(key, len, "%s%s", PKGMAP_NPM_DEPENDENCY_KEY, entry->pkg_name);
            if (cbm_ht_has(map, key)) {
                free(key);
                continue;
            }
            cbm_ht_set(map, key, pkgmap_npm_dependency_value);
            added++;
        }
    }
    return added;
}

/* True when some package.json of the tree declares `package` as a registry
 * dependency. */
static bool pkgmap_declares_npm_dependency(const CBMHashTable *pkgmap, const char *package) {
    char key[PKGMAP_PATH_BUF];
    int n = snprintf(key, sizeof(key), "%s%s", PKGMAP_NPM_DEPENDENCY_KEY, package);
    return pkgmap && n > 0 && (size_t)n < sizeof(key) && cbm_ht_has(pkgmap, key);
}

CBMHashTable *cbm_pkgmap_build(cbm_pkg_entries_t *worker_entries, int worker_count,
                               const char *project_name) {
    /* Count total entries */
    int total = 0;
    for (int w = 0; w < worker_count; w++) {
        total += worker_entries[w].count;
    }
    if (total == 0) {
        return NULL;
    }

    const cbm_pkg_entry_t **candidates =
        (const cbm_pkg_entry_t **)calloc((size_t)total, sizeof(*candidates));
    if (!candidates) {
        return NULL;
    }
    int candidate_count = 0;
    for (int w = 0; w < worker_count; w++) {
        const cbm_pkg_entries_t *we = &worker_entries[w];
        for (int i = 0; i < we->count; i++) {
            if (!we->items[i].pkg_name || !we->items[i].entry_rel) {
                continue;
            }
            candidates[candidate_count++] = &we->items[i];
        }
    }
    qsort(candidates, (size_t)candidate_count, sizeof(*candidates), pkgmap_candidate_cmp);

    CBMHashTable *map = cbm_ht_create(PKGMAP_HT_INIT);
    int merged = 0;

    for (int i = 0; i < candidate_count; i++) {
        const cbm_pkg_entry_t *entry = candidates[i];
        /* Duplicate name: the first in merge order wins. */
        if (cbm_ht_has(map, entry->pkg_name)) {
            continue;
        }
        /* Convert entry_rel to QN: project.dir.parts */
        char *qn = cbm_pipeline_fqn_module(project_name, entry->entry_rel);
        if (!qn) {
            continue;
        }

        /* Transfer ownership: key = strdup'd pkg_name, value = qn */
        char *key = strdup(entry->pkg_name);
        cbm_ht_set(map, key, qn);
        merged++;
    }
    free(candidates);
    int declared = pkgmap_add_npm_dependencies(map, worker_entries, worker_count);

    if (merged == 0 && declared == 0) {
        cbm_ht_free(map);
        return NULL;
    }
    cbm_log_info("pkgmap.build", "entries", pkgmap_itoa(merged));
    if (declared > 0) {
        cbm_log_info("pkgmap.build", "npm_dependencies", pkgmap_itoa(declared));
    }
    return map;
}

/* Returns true if basename is a package manifest we know how to parse.
 * Used by the filesystem walker; cbm_pkgmap_try_parse is the source of
 * truth for which basenames produce entries. */
static bool is_pkgmap_manifest_basename(const char *basename) {
    if (!basename) {
        return false;
    }
    if (strcmp(basename, "package.json") == 0 || strcmp(basename, "go.mod") == 0 ||
        strcmp(basename, "Cargo.toml") == 0 || strcmp(basename, "pyproject.toml") == 0 ||
        strcmp(basename, "composer.json") == 0 || strcmp(basename, "pubspec.yaml") == 0 ||
        strcmp(basename, "pom.xml") == 0 || strcmp(basename, "build.gradle") == 0 ||
        strcmp(basename, "build.gradle.kts") == 0 || strcmp(basename, "mix.exs") == 0 ||
        strcmp(basename, "Package.swift") == 0) {
        return true;
    }
    return ends_with(basename, ".gemspec");
}

/* Stat a path, skipping symlinks. Returns 0 on success, -1 to skip.
 * On POSIX, lstat + S_ISLNK avoids following symlink cycles. On Windows
 * we use the UTF-8-safe wide stat (mirroring discover.c's wide_stat);
 * reparse points (junctions/symlinks) are detected separately by
 * pkgmap_is_reparse_point below before we descend. Mirrors discover.c's
 * safe_stat. */
static int pkgmap_safe_stat(const char *abs_path, struct stat *st) {
#ifdef _WIN32
    wchar_t *wpath = cbm_utf8_to_wide(abs_path);
    if (!wpath) {
        return CBM_NOT_FOUND;
    }
    struct _stat64 wst;
    int ret = _wstat64(wpath, &wst);
    free(wpath);
    if (ret != 0) {
        return CBM_NOT_FOUND;
    }
    st->st_mode = wst.st_mode;
    st->st_size = wst.st_size;
    st->st_mtime = wst.st_mtime;
    return 0;
#else
    if (lstat(abs_path, st) != 0) {
        return CBM_NOT_FOUND;
    }
    if (S_ISLNK(st->st_mode)) {
        return CBM_NOT_FOUND;
    }
    return 0;
#endif
}

/* True if abs_path is a Windows reparse point (directory junction or
 * symlink). Following these is the documented cause of the historic CI
 * hang, so we skip them before recursing. On POSIX this is a no-op
 * (symlinks are already filtered by pkgmap_safe_stat's S_ISLNK check).
 * Note: the PKGMAP_WALK_MAX_DEPTH bound below is the hard termination
 * guarantee; this check is a best-effort early skip on top of it. */
#ifdef _WIN32
static bool pkgmap_is_reparse_point(const char *abs_path) {
    wchar_t *wpath = cbm_utf8_to_wide(abs_path);
    if (!wpath) {
        return false;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    free(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}
#endif

/* Recursive filesystem walker that finds and parses package manifest
 * files independently of the main discovery filter. The main discovery
 * filter intentionally hides package.json / composer.json etc. from
 * code indexing (they're config, not source), but pass_pkgmap still
 * needs to read them to resolve workspace imports. Skips directories
 * matched by the shared cbm_should_skip_dir helper so we don't walk
 * node_modules, .git, build, etc. Returns the number of manifests
 * parsed, accumulated across the whole walk.
 *
 * Cross-platform: uses the portable cbm_opendir/cbm_readdir/cbm_closedir
 * API (same as src/discover/discover.c) and the symlink-skipping
 * pkgmap_safe_stat. Termination is guaranteed by the PKGMAP_WALK_MAX_DEPTH
 * recursion bound — even directory junctions / symlink cycles cannot make
 * it hang. On Windows we additionally skip reparse points before
 * descending as a best-effort early-out. */
static int pkgmap_walk_dir(const char *abs_dir, const char *rel_dir, cbm_pkg_entries_t *entries,
                           int depth, char **excluded_dirs, int excluded_count) {
    if (depth >= PKGMAP_WALK_MAX_DEPTH) {
        cbm_log_info("pkgmap.walk", "depth_cap", rel_dir && rel_dir[0] ? rel_dir : ".");
        return 0;
    }
    cbm_dir_t *dir = cbm_opendir(abs_dir);
    if (!dir) {
        return 0;
    }
    int parsed = 0;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        const char *name = entry->name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        char abs_path[PKGMAP_PATH_BUF];
        char rel_path[PKGMAP_PATH_BUF];
        snprintf(abs_path, sizeof(abs_path), "%s/%s", abs_dir, name);
        if (rel_dir && rel_dir[0]) {
            snprintf(rel_path, sizeof(rel_path), "%s/%s", rel_dir, name);
        } else {
            snprintf(rel_path, sizeof(rel_path), "%s", name);
        }
        struct stat st;
        if (pkgmap_safe_stat(abs_path, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (cbm_should_skip_dir(name, CBM_MODE_FULL) ||
                cbm_pipeline_relpath_is_excluded(rel_path, excluded_dirs, excluded_count)) {
                continue;
            }
#ifdef _WIN32
            /* Don't follow Windows directory junctions — they can form
             * cycles. The depth bound is the hard guarantee; this just
             * avoids wasted descent. (POSIX symlinks are already skipped by
             * pkgmap_safe_stat's S_ISLNK check.) */
            if (pkgmap_is_reparse_point(abs_path)) {
                continue;
            }
#endif
            parsed += pkgmap_walk_dir(abs_path, rel_path, entries, depth + 1, excluded_dirs,
                                      excluded_count);
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            continue;
        }
        if (!is_pkgmap_manifest_basename(name)) {
            continue;
        }
        int source_len = 0;
        char *source = pkgmap_read_file(abs_path, &source_len);
        if (!source) {
            continue;
        }
        if (cbm_pkgmap_try_parse(name, rel_path, source, source_len, entries)) {
            parsed++;
        }
        free(source);
    }
    cbm_closedir(dir);
    return parsed;
}

/* Scan a repository for package manifest files via the filesystem
 * walker above. Always-available companion to the parallel path's
 * per-worker manifest parsing, which is bound to whatever `files[]`
 * the discoverer produces and therefore misses ignored manifests like
 * package.json. NULL-safe; returns 0 entries when repo_path is unset.
 *
 * Cross-platform: the walk runs on every platform via pkgmap_walk_dir,
 * which is depth-bounded (PKGMAP_WALK_MAX_DEPTH) and skips symlinks /
 * Windows reparse points, so it cannot hang on directory junctions.
 * This is what lets bare workspace imports (e.g. "@org/pkg" declared in
 * an ignored package.json) resolve on Windows as well as POSIX. */
int cbm_pkgmap_scan_repo(const char *repo_path, cbm_pkg_entries_t *entries, char **excluded_dirs,
                         int excluded_count) {
    if (!repo_path || !entries) {
        return 0;
    }
    int parsed = pkgmap_walk_dir(repo_path, "", entries, 0, excluded_dirs, excluded_count);
    cbm_log_info("pkgmap.scan_repo", "manifests", pkgmap_itoa(parsed));
    return parsed;
}

/* Build pkgmap for sequential path (reads manifest files directly) */
CBMHashTable *cbm_pkgmap_build_from_files(const cbm_file_info_t *files, int file_count,
                                          const char *project_name) {
    cbm_pkg_entries_t entries;
    cbm_pkg_entries_init(&entries);

    for (int i = 0; i < file_count; i++) {
        const char *basename = path_basename(files[i].rel_path);
        if (!is_pkgmap_manifest_basename(basename)) {
            continue;
        }

        /* Read file */
        int source_len = 0;
        char *source = pkgmap_read_file(files[i].path, &source_len);
        if (!source) {
            continue;
        }
        cbm_pkgmap_try_parse(basename, files[i].rel_path, source, source_len, &entries);
        free(source);
    }

    CBMHashTable *map = cbm_pkgmap_build(&entries, SKIP_ONE, project_name);
    cbm_pkg_entries_free(&entries);
    return map;
}

/* Variant of cbm_pkgmap_build_from_files that ALSO walks the repo
 * filesystem to pick up manifests filtered out by the main discoverer
 * (the canonical case: package.json, which is in IGNORED_JSON_FILES).
 * Falls back to the files[]-only behaviour if repo_path is NULL. */
CBMHashTable *cbm_pkgmap_build_from_repo(const char *repo_path, const cbm_file_info_t *files,
                                         int file_count, const char *project_name,
                                         char **excluded_dirs, int excluded_count) {
    cbm_pkg_entries_t entries;
    cbm_pkg_entries_init(&entries);

    /* Manifests already visible through discovery (Cargo.toml, go.mod,
     * pyproject.toml, ...). package.json typically isn't, but we still
     * harvest whatever the discovery filter exposed in case downstream
     * filters change. */
    int from_files = 0;
    for (int i = 0; i < file_count; i++) {
        const char *basename = path_basename(files[i].rel_path);
        if (!is_pkgmap_manifest_basename(basename)) {
            continue;
        }
        from_files++;
        int source_len = 0;
        char *source = pkgmap_read_file(files[i].path, &source_len);
        if (!source) {
            continue;
        }
        cbm_pkgmap_try_parse(basename, files[i].rel_path, source, source_len, &entries);
        free(source);
    }

    int from_walk = cbm_pkgmap_scan_repo(repo_path, &entries, excluded_dirs, excluded_count);
    cbm_log_info("pkgmap.scan", "manifests_from_files", pkgmap_itoa(from_files),
                 "manifests_from_walk", pkgmap_itoa(from_walk), "entries",
                 pkgmap_itoa(entries.count));
    CBMHashTable *map = cbm_pkgmap_build(&entries, SKIP_ONE, project_name);
    cbm_pkg_entries_free(&entries);
    return map;
}

static void pkgmap_free_entry(const char *key, void *value, void *userdata) {
    (void)userdata;
    if (pkgmap_is_npm_dependency_key(key)) {
        free((void *)key); /* the value is the shared static one */
        return;
    }
    free((void *)key);
    free(value);
}

void cbm_pkgmap_free(CBMHashTable *pkgmap) {
    if (!pkgmap) {
        return;
    }
    cbm_ht_foreach(pkgmap, pkgmap_free_entry, NULL);
    cbm_ht_free(pkgmap);
}

/* ── Resolver ──────────────────────────────────────────────────── */

/* Try slash-based prefix matching (Go: github.com/foo/bar/pkg/utils).
 * Returns heap QN or NULL. */
static char *resolve_slash_prefix(CBMHashTable *map, const char *module_path) {
    char *buf = strdup(module_path);
    if (!buf) {
        return NULL;
    }
    for (char *slash = buf + strlen(buf) - SKIP_ONE; slash > buf; slash--) {
        if (*slash != '/') {
            continue;
        }
        *slash = '\0';
        const char *base_qn = (const char *)cbm_ht_get(map, buf);
        if (!base_qn) {
            continue;
        }
        const char *subpath = module_path + (size_t)(slash - buf) + SKIP_ONE;
        char result[PKGMAP_PATH_BUF];
        snprintf(result, sizeof(result), "%s.%s", base_qn, subpath);
        /* Replace / with . in the appended part */
        for (char *c = result + strlen(base_qn) + SKIP_ONE; *c; c++) {
            if (*c == '/') {
                *c = '.';
            }
        }
        free(buf);
        return strdup(result);
    }
    free(buf);
    return NULL;
}

/* Try dot-based prefix matching (Java: com.myorg.pkg.Foo).
 * Returns heap QN or NULL. */
static char *resolve_dot_prefix(CBMHashTable *map, const char *module_path,
                                const char *project_name) {
    char *buf = strdup(module_path);
    if (!buf) {
        return NULL;
    }
    for (char *dot = buf + strlen(buf) - SKIP_ONE; dot > buf; dot--) {
        if (*dot != '.') {
            continue;
        }
        *dot = '\0';
        const char *base_qn = (const char *)cbm_ht_get(map, buf);
        if (!base_qn) {
            continue;
        }
        const char *subpath = module_path + (size_t)(dot - buf) + SKIP_ONE;
        char subpath_slashed[PKGMAP_PATH_BUF];
        snprintf(subpath_slashed, sizeof(subpath_slashed), "%s", subpath);
        for (char *c = subpath_slashed; *c; c++) {
            if (*c == '.') {
                *c = '/';
            }
        }
        char result[PKGMAP_PATH_BUF];
        snprintf(result, sizeof(result), "%s/%s", base_qn, subpath_slashed);
        free(buf);
        return cbm_pipeline_fqn_module(project_name, result);
    }
    free(buf);
    return NULL;
}

/* Try backslash-based prefix matching (PHP PSR-4: App\\Controllers\\Foo).
 * Returns heap QN or NULL. */
static char *resolve_backslash_prefix(CBMHashTable *map, const char *module_path,
                                      const char *project_name) {
    char *buf = strdup(module_path);
    if (!buf) {
        return NULL;
    }
    for (char *bs = buf + strlen(buf) - SKIP_ONE; bs > buf; bs--) {
        if (*bs != '\\') {
            continue;
        }
        *bs = '\0';
        char prefix[PKGMAP_PATH_BUF];
        snprintf(prefix, sizeof(prefix), "%s\\", buf);
        const char *base_dir = (const char *)cbm_ht_get(map, prefix);
        if (!base_dir) {
            continue;
        }
        const char *subpath = module_path + (size_t)(bs - buf) + SKIP_ONE;
        char path_result[PKGMAP_PATH_BUF];
        snprintf(path_result, sizeof(path_result), "%s/%s", base_dir, subpath);
        for (char *c = path_result; *c; c++) {
            if (*c == '\\') {
                *c = '/';
            }
        }
        free(buf);
        return cbm_pipeline_fqn_module(project_name, path_result);
    }
    free(buf);
    return NULL;
}

/* Python pyproject entries (parse_pyproject_toml) map the distribution name to
 * its package's `__init__` module, the src/ layout registered first, so the
 * map always holds `<proj>.src.<name>.__init__`. Neither generic resolver
 * handles that value: the exact lookup names a module a flat layout does not
 * have, and the dot-prefix resolver treats the QN as a directory path and
 * yields `<proj>.<proj>.src...`. For a repository whose pyproject name is its
 * own package (fastapi, flask, requests) cbm_pipeline_resolve_module then
 * resolves none of the absolute self-imports, and the #2127 external-import
 * gate read every one of them as a stdlib/third-party import. Returns heap
 * QN, or NULL when module_path is not under a Python entry. The default
 * resolution wins when it names a node (flat layout); otherwise the entry's
 * package directory replaces the name, resolved by the default convention
 * (src/ layout). Only the in-project test uses it: Strategy 1 keeps its
 * existing answer, because a corrected `from pkg import X` lands on the
 * package Folder, which carries no re-exported X (the leaf-name fallback
 * reaches `pkg.mod.X` and the cross-file LSP types through it). */
static char *resolve_python_pkg_entry(const cbm_pipeline_ctx_t *ctx, CBMHashTable *pkgmap,
                                      const char *module_path) {
    static const char init_suffix[] = ".__init__";
    char buf[PKGMAP_PATH_BUF];
    snprintf(buf, sizeof(buf), "%s", module_path);
    const char *entry_qn = NULL;
    const char *rest = NULL;
    const char *full_end = buf + strlen(buf);
    for (const char *end = full_end;;) {
        const char *v = (const char *)cbm_ht_get(pkgmap, buf);
        if (v && ends_with(v, init_suffix)) {
            entry_qn = v;
            rest = end != full_end ? module_path + (end - buf) + SKIP_ONE : NULL;
            break;
        }
        char *dot = strrchr(buf, '.');
        if (!dot) {
            break;
        }
        *dot = '\0';
        end = dot;
    }
    if (!entry_qn) {
        return NULL;
    }
    char *fallback = cbm_pipeline_fqn_module(ctx->project_name, module_path);
    if (fallback && ctx->gbuf && cbm_gbuf_find_by_qn(ctx->gbuf, fallback)) {
        return fallback;
    }
    free(fallback);
    if (!rest) {
        return strdup(entry_qn);
    }
    /* `<proj>.src.<name>.__init__` -> package path `src.<name>`, then the
     * import's remaining segments under it. */
    size_t proj_len = strlen(ctx->project_name);
    size_t qn_len = strlen(entry_qn);
    if (strncmp(entry_qn, ctx->project_name, proj_len) != 0 || entry_qn[proj_len] != '.' ||
        qn_len < proj_len + SKIP_ONE + sizeof(init_suffix) - SKIP_ONE) {
        return strdup(entry_qn);
    }
    const char *pkg_dir = entry_qn + proj_len + SKIP_ONE;
    int pkg_dir_len = (int)(qn_len - proj_len - SKIP_ONE - (sizeof(init_suffix) - SKIP_ONE));
    char path[PKGMAP_PATH_BUF];
    snprintf(path, sizeof(path), "%.*s.%s", pkg_dir_len, pkg_dir, rest);
    return cbm_pipeline_fqn_module(ctx->project_name, path);
}

/* Map an alias-resolved file path to its module QN. Explicit JS/TS and
 * JSON extensions name a module even when a dotted-name module also exists.
 * For another indexed extension a QN alone proves nothing: filename dots and
 * path separators both become dots. So the file path decides, in this order:
 * a module at exactly that path (styles.css, also beside styles.css.ts), then
 * a dotted-name module at that path plus a module extension (theme.css.ts
 * imported as ~/theme.css), then the extension drops. A bundler ?query or a
 * #fragment on the basename is not part of the extension; a `?` in a folder
 * name is part of the path. Unknown suffixes such as cat.service stay intact.
 * The shared alias resolver is unchanged, so doc links keep the file identity
 * they had. */
static char *alias_module_qn(const cbm_pipeline_ctx_t *ctx, const char *module_path,
                             char *aliased) {
    static const char *const module_exts[] = {".ts",  ".tsx", ".js",  ".jsx", ".mjs",
                                              ".cjs", ".mts", ".cts", ".json"};
    /* The import spelled a module extension and the alias resolver removed
     * it: what is left is the whole file stem, dots included
     * (~/tokens.css.ts names tokens.css.ts, never tokens.css). */
    size_t mlen = strlen(module_path);
    size_t alen = strlen(aliased);
    for (size_t i = 0; i < sizeof(module_exts) / sizeof(module_exts[0]); i++) {
        size_t elen = strlen(module_exts[i]);
        bool spelled = mlen > elen && strcmp(module_path + mlen - elen, module_exts[i]) == 0;
        bool still_there = alen > elen && strcmp(aliased + alen - elen, module_exts[i]) == 0;
        if (spelled && !still_there) {
            return cbm_pipeline_fqn_folder(ctx->project_name, aliased);
        }
    }
    char *slash = strrchr(aliased, '/');
    char *base = slash ? slash + SKIP_ONE : aliased;
    char *query = strchr(base, '?');
    if (query) {
        *query = '\0';
    }
    char *ext = strrchr(base, '.');
    char *fragment = ext ? strchr(ext, '#') : NULL;
    if (fragment) {
        *fragment = '\0';
    }
    for (size_t i = 0; ext && i < sizeof(module_exts) / sizeof(module_exts[0]); i++) {
        if (strcmp(ext, module_exts[i]) == 0) {
            return cbm_pipeline_fqn_module(ctx->project_name, aliased);
        }
    }
    char *kept = cbm_pipeline_fqn_folder(ctx->project_name, aliased);
    if (!kept || !ext || ext == base || cbm_language_for_extension(ext) == CBM_LANG_COUNT) {
        return kept;
    }
    char *stripped = cbm_pipeline_fqn_module(ctx->project_name, aliased);
    const cbm_gbuf_node_t *node =
        ctx->gbuf && stripped ? cbm_gbuf_find_by_qn(ctx->gbuf, stripped) : NULL;
    bool exact = node && node->label && strcmp(node->label, "Module") == 0 && node->file_path &&
                 strcmp(node->file_path, aliased) == 0;
    node = ctx->gbuf && !exact ? cbm_gbuf_find_by_qn(ctx->gbuf, kept) : NULL;
    size_t len = strlen(aliased);
    if (node && node->label && strcmp(node->label, "Module") == 0 && node->file_path &&
        strncmp(node->file_path, aliased, len) == 0) {
        for (size_t i = 0; i < sizeof(module_exts) / sizeof(module_exts[0]); i++) {
            if (strcmp(node->file_path + len, module_exts[i]) == 0) {
                free(stripped);
                return kept;
            }
        }
    }
    free(kept);
    return stripped;
}

char *cbm_pipeline_resolve_module(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                  const char *module_path) {
    if (!ctx || !module_path) {
        return cbm_pipeline_fqn_module(ctx ? ctx->project_name : NULL, module_path);
    }

    /* 1. Try relative import resolution (existing logic) */
    char *resolved = cbm_pipeline_resolve_relative_import(source_rel, module_path);
    if (resolved) {
        /* The relative resolver has already removed an explicit JS/TS file
         * extension.  Treat the remaining path as a module path verbatim so a
         * dotted extensionless basename such as `featureX.engine` is not
         * stripped a second time by cbm_pipeline_fqn_module. */
        char *qn = cbm_pipeline_fqn_folder(ctx->project_name, resolved);
        free(resolved);
        return qn;
    }

    /* 1b. Try build-tool path aliases (tsconfig/jsconfig paths today;
     *     other loaders can register here later). Independent of pkgmap. */
    if (ctx->path_aliases && source_rel) {
        const cbm_path_alias_map_t *amap =
            cbm_path_alias_find_for_file(ctx->path_aliases, source_rel);
        if (amap) {
            char *aliased = cbm_path_alias_resolve(amap, module_path);
            if (aliased) {
                char *qn = alias_module_qn(ctx, module_path, aliased);
                free(aliased);
                return qn;
            }
        }
    }

    /* 2. No pkgmap → fall through immediately */
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (!pkgmap) {
        return cbm_pipeline_fqn_module(ctx->project_name, module_path);
    }

    /* 3. Exact lookup */
    const char *mapped_qn = (const char *)cbm_ht_get(pkgmap, module_path);
    if (mapped_qn) {
        return strdup(mapped_qn);
    }

    /* 4. Prefix matching by separator type */
    char *result = resolve_slash_prefix(pkgmap, module_path);
    if (!result) {
        result = resolve_dot_prefix(pkgmap, module_path, ctx->project_name);
    }
    if (!result) {
        result = resolve_backslash_prefix(pkgmap, module_path, ctx->project_name);
    }
    if (result) {
        return result;
    }

    /* 5. Fallthrough to default resolution */
    return cbm_pipeline_fqn_module(ctx->project_name, module_path);
}

/* ── Import-target node resolver ─────────────────────────────────── */

/* Return the last path segment of an import string, recognizing the separators
 * used across languages: '.', '/', '\\', and "::".  Returns a pointer into
 * `path` (no allocation). */
static const char *import_last_segment(const char *path) {
    const char *seg = path;
    for (const char *p = path; *p; p++) {
        if (*p == '.' || *p == '/' || *p == '\\' || *p == ':') {
            seg = p + 1;
        }
    }
    return seg;
}

/* Derive a representative imported symbol name from a raw module/use path,
 * stripping language decorations so it can be matched against an in-graph node:
 *   - trailing alias " as X"      (Rust/Kotlin)
 *   - trailing glob "::*" / ".*"  (Rust/Kotlin/Java wildcard)
 *   - brace groups "{a, b, ...}"  (Rust grouped use) → first member
 * Writes the result into `out` (size `outsz`) and returns it, or NULL if none.
 * For grouped/braced forms the first listed symbol is used as the representative
 * (the tests only require at least one resolved IMPORTS edge per statement). */
static const char *import_candidate_symbol(const char *module_path, char *out, size_t outsz) {
    if (!module_path || !module_path[0]) {
        return NULL;
    }
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", module_path);

    /* Brace group: `prefix::{a, b}` → take first member `a`. */
    char *brace = strchr(buf, '{');
    if (brace) {
        char *first = brace + 1;
        char *end = first;
        while (*end && *end != ',' && *end != '}') {
            end++;
        }
        *end = '\0';
        /* Trim whitespace. */
        while (*first == ' ' || *first == '\t') {
            first++;
        }
        char *t = first + strlen(first);
        while (t > first && (t[-1] == ' ' || t[-1] == '\t')) {
            *--t = '\0';
        }
        if (first[0] && strcmp(first, "self") != 0) {
            snprintf(out, outsz, "%s", first);
            return out;
        }
        /* `{self, ...}` → fall back to the path before the brace group. */
        *brace = '\0';
    }

    /* Strip trailing " as <alias>". */
    char *as = strstr(buf, " as ");
    if (as) {
        *as = '\0';
    }

    /* Strip trailing glob and separator noise. */
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '*' || buf[len - 1] == ':' || buf[len - 1] == '.' ||
                       buf[len - 1] == '/' || buf[len - 1] == '\\' || buf[len - 1] == ' ')) {
        buf[--len] = '\0';
    }
    if (!buf[0]) {
        return NULL;
    }
    const char *seg = import_last_segment(buf);
    if (!seg || !seg[0] || strcmp(seg, "*") == 0) {
        return NULL;
    }
    snprintf(out, outsz, "%s", seg);
    return out;
}

/* True for node labels that represent an importable definition (so a symbol-name
 * fallback does not link to, e.g., a Variable or Field). */
static bool import_targetable_label(const char *label) {
    if (!label) {
        return false;
    }
    static const char *ok[] = {"Class", "Interface", "Function", "Method", "Module", "Struct",
                               "Enum",  "Trait",     "Type",     "File",   NULL};
    for (const char **l = ok; *l; l++) {
        if (strcmp(*l, label) == 0) {
            return true;
        }
    }
    return false;
}

/* #2127: a Python import path spells the module chain that owns the imported
 * name (`from unittest.mock import patch` -> unittest, mock). Strategy 3 matches
 * the leaf name alone, so an EXTERNAL import (stdlib / third party: no project
 * module, Strategy 1 misses) bound to any same-named project definition -- a
 * REST view's `patch` handler became the target of every mock.patch call at
 * import_map confidence. For such an external import, accept a symbol hit only
 * when the module segments preceding `name` in the import path occur, in
 * order, among the hit's enclosing QN segments -- a src/ layout or sys.path
 * root the module resolver missed (`from template_tests.utils import setup` ->
 * proj.tests.template_tests.utils.setup) still qualifies. Relative prefixes
 * (leading dots) carry no segment and are skipped. Imports of project modules
 * are never judged by it (they may re-export from anywhere). Python only. */
enum { PY_IMPORT_MAX_SEGS = 64 };
bool cbm_python_import_path_matches_qn(const char *module_path, const char *name,
                                       const char *hit_qn) {
    if (!module_path || !name || !hit_qn) {
        return true;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s", module_path);
    char *as = strstr(path, " as ");
    if (as) {
        *as = '\0';
    }
    const char *p = path;
    while (*p == '.') {
        p++;
    }
    /* Segments of the import path; name_at = index of the LAST `name`. */
    const char *segs[PY_IMPORT_MAX_SEGS];
    size_t lens[PY_IMPORT_MAX_SEGS];
    int nseg = 0;
    int name_at = -1;
    size_t name_len = strlen(name);
    while (*p && nseg < PY_IMPORT_MAX_SEGS) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == name_len && strncmp(p, name, len) == 0) {
            name_at = nseg;
        }
        segs[nseg] = p;
        lens[nseg] = len;
        nseg++;
        if (!dot) {
            break;
        }
        p = dot + SKIP_ONE;
    }
    if (name_at <= 0) {
        return true; /* no module chain before the name: nothing to check */
    }
    /* Ordered-subsequence match against the hit's enclosing segments (every
     * segment before the hit's own leaf). */
    const char *leaf = strrchr(hit_qn, '.');
    const char *q = hit_qn;
    int want = 0;
    while (want < name_at && leaf && q < leaf) {
        const char *dot = strchr(q, '.');
        size_t len = (size_t)(dot - q);
        if (len == lens[want] && strncmp(q, segs[want], len) == 0) {
            want++;
        }
        q = dot + SKIP_ONE;
    }
    return want == name_at;
}

/* #2127, call side: an imported name binds the file's identifier to that
 * import for the whole module, exactly like a parameter binds it for a body.
 * When the import could not be materialized (external module) the resolver
 * falls through to project-wide short-name strategies and binds `patch(...)`
 * (or `mock.patch(...)`) to whatever project definition shares the leaf. True
 * when the callee's root identifier is bound by this file's Python imports and
 * EVERY such binding's module chain (`unittest.mock` for `from unittest.mock
 * import patch`; the callee's own dotted path for a root `import a.b`) is
 * absent from `resolved_qn`'s enclosing segments AND the binding is external
 * (no IMPORTS edge materialized it: the module is not in the project). An
 * internal binding is never judged here -- a project module can re-export a
 * name from anywhere -- and a chain consistent with the target (src/ layout)
 * keeps the edge. `gbuf` NULL means "no IMPORTS edges" (all external). */
static bool python_import_local_materialized(const cbm_gbuf_t *gbuf, const char *project_name,
                                             const char *rel_path, const char *local_name) {
    if (!gbuf || !rel_path) {
        return false;
    }
    char *file_qn = cbm_pipeline_fqn_compute(project_name, rel_path, "__file__");
    const cbm_gbuf_node_t *file_node = file_qn ? cbm_gbuf_find_by_qn(gbuf, file_qn) : NULL;
    free(file_qn);
    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    if (!file_node || cbm_gbuf_find_edges_by_source_type(gbuf, file_node->id, "IMPORTS", &edges,
                                                         &edge_count) != 0) {
        return false;
    }
    char needle[CBM_SZ_256];
    snprintf(needle, sizeof(needle), "\"local_name\":\"%s\"", local_name);
    for (int i = 0; i < edge_count; i++) {
        if (edges[i]->properties_json && strstr(edges[i]->properties_json, needle)) {
            return true;
        }
    }
    return false;
}

bool cbm_python_import_binding_contradicts(const CBMImportArray *imports, const char *callee_name,
                                           const char *resolved_qn, const cbm_gbuf_t *gbuf,
                                           const char *project_name, const char *rel_path) {
    if (!imports || imports->count <= 0 || !callee_name || !callee_name[0] || !resolved_qn ||
        !resolved_qn[0]) {
        return false;
    }
    const char *root_end = strchr(callee_name, '.');
    size_t root_len = root_end ? (size_t)(root_end - callee_name) : strlen(callee_name);
    bool bound = false;
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        /* A def's own import says nothing about the name elsewhere in the file. */
        if (!imp->local_name || !imp->module_path || imp->function_scope ||
            strlen(imp->local_name) != root_len ||
            strncmp(imp->local_name, callee_name, root_len) != 0) {
            continue;
        }
        char full[1024];
        snprintf(full, sizeof(full), "%s", imp->module_path);
        char *as = strstr(full, " as ");
        if (as) {
            *as = '\0';
        }
        const char *path_leaf_seg = strrchr(full, '.');
        bool from_import = path_leaf_seg && strcmp(path_leaf_seg + SKIP_ONE, imp->local_name) == 0;
        if (!as && !from_import && strncmp(full, callee_name, root_len) == 0 &&
            (full[root_len] == '.' || full[root_len] == '\0')) {
            /* `import a.b` binds the ROOT package `a`: the callee already
             * spells its own full dotted path (`a.b.f()`). */
            snprintf(full, sizeof(full), "%s", callee_name);
        } else if (!as && !path_leaf_seg && full[0] != '.' && strcmp(full, imp->local_name) != 0) {
            /* `import m as y` (the extractor stores module_path `m`, local
             * `y`; a from-import always spells a dotted path): `y` IS module
             * `m`, so `y.T` spells `m.T`. */
            snprintf(full, sizeof(full), "%s%s", imp->module_path, callee_name + root_len);
        }
        /* Otherwise (`from m import x [as y]`) only the import's own module
         * chain is evidence: members reached THROUGH x (`x.objects.create`)
         * may live on any type, so they are not compared. */
        const char *leaf = strrchr(full, '.');
        leaf = leaf ? leaf + SKIP_ONE : full;
        if (cbm_python_import_path_matches_qn(full, leaf, resolved_qn) ||
            python_import_local_materialized(gbuf, project_name, rel_path, imp->local_name)) {
            return false; /* consistent with the target, or a project import */
        }
        bound = true;
    }
    return bound;
}

/* See pipeline_internal.h. The one owner of the language gate for
 * cbm_suppress_external_import_shadow (#1355, registry.cpp), so
 * the sequential and parallel resolvers cannot diverge. Python is left to its
 * own import-binding guard (#2127, cbm_python_import_binding_contradicts): it
 * already drops a weak match that contradicts an external import's module
 * chain, and it knows a pyproject-named package's absolute self-imports are
 * internal (`from fastapi.responses import X` inside fastapi), which this
 * specifier-shape test would read as external. */
bool cbm_suppress_external_import_call(CBMLanguage lang, const char *callee_name,
                                       const char *strategy, const CBMImportArray *file_imports,
                                       const char **import_map_keys, int import_map_count) {
    if (lang == CBM_LANG_PYTHON) {
        return false;
    }
    return cbm_suppress_external_import_shadow(callee_name, strategy, file_imports, import_map_keys,
                                               import_map_count, cbm_pipeline_get_pkgmap(),
                                               cbm_pipeline_get_nsmap());
}

/* Base-class twin of the #2127 call gate. `class SimpleTestCase(
 * unittest.TestCase)` under `import unittest` names the STDLIB base; the
 * registry's same-module suffix fallback (`unittest.TestCase` -> module's
 * `TestCase`) or a short-name strategy bound it to a same-named PROJECT class
 * (django: an inheritance cycle SimpleTestCase -> TestCase ->
 * TransactionTestCase -> SimpleTestCase, plus fabricated OVERRIDEs). An
 * external import binding (never materialized as an IMPORTS edge) whose
 * module chain the target does not spell can never be that target, whatever
 * the registry strategy. Exact metadata import maps remain valid when the
 * target spells the imported module chain. Every base resolver (sequential
 * + parallel semantic, cross-LSP pxc) calls this ONE
 * gate so the venues cannot diverge. Python only. */
bool cbm_python_external_base_contradicts(CBMLanguage lang, const CBMImportArray *imports,
                                          const char *base_spelling, const char *base_qn,
                                          const cbm_gbuf_t *gbuf, const char *project_name,
                                          const char *rel_path) {
    return lang == CBM_LANG_PYTHON &&
           cbm_python_import_binding_contradicts(imports, base_spelling, base_qn, gbuf,
                                                 project_name, rel_path);
}

/* #2127: whether a Python import's module lives in this project. Relative
 * imports always do; otherwise the module part (the path minus the imported
 * name) must resolve to a graph node. Strategy 1 has already failed on the
 * full path when this is asked. */
static bool python_import_module_in_project(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                            const char *module_path) {
    if (!module_path || module_path[0] == '.') {
        return true;
    }
    char part[1024];
    snprintf(part, sizeof(part), "%s", module_path);
    char *as = strstr(part, " as ");
    if (as) {
        *as = '\0';
    }
    char *dot = strrchr(part, '.');
    if (!dot) {
        return false; /* `import x`: Strategy 1 already missed x itself */
    }
    *dot = '\0';
    char *qn = cbm_pipeline_resolve_module(ctx, source_rel, part);
    bool found = qn && cbm_gbuf_find_by_qn(ctx->gbuf, qn) != NULL;
    free(qn);
    CBMHashTable *pkgmap = found ? NULL : cbm_pipeline_get_pkgmap();
    if (pkgmap) {
        /* A package named by the project's own pyproject (see
         * resolve_python_pkg_entry) is in the project. */
        char *py_qn = resolve_python_pkg_entry(ctx, pkgmap, part);
        found = py_qn && cbm_gbuf_find_by_qn(ctx->gbuf, py_qn) != NULL;
        free(py_qn);
    }
    return found;
}

/* `import a.b` / `import a` (as opposed to `from a import b`): every segment
 * names a module. The extractor binds the ROOT (`a`) for a dotted plain
 * import and the leaf for a from-import; a dot-less path is always a plain
 * import. An aliased form is ambiguous and reads as a from-import. */
static bool python_is_plain_module_import(const CBMImport *imp) {
    const char *p = imp->module_path;
    if (!p || p[0] == '.' || strstr(p, " as ")) {
        return false;
    }
    const char *first_dot = strchr(p, '.');
    if (!first_dot) {
        return true;
    }
    const char *leaf = strrchr(p, '.') + SKIP_ONE;
    size_t root_len = (size_t)(first_dot - p);
    return imp->local_name && strlen(imp->local_name) == root_len &&
           strncmp(imp->local_name, p, root_len) == 0 && strcmp(leaf, imp->local_name) != 0;
}

/* #2127: Strategy 3 hit filter for an EXTERNAL Python import. The hit must
 * spell the import's module chain (a src/ layout the module resolver missed
 * still does), and whatever names a module -- an enclosing path segment, or
 * any segment of a plain `import x` -- can only be a Module/File node (`import
 * copy` must not fall back to a project method called `copy`). */
static bool python_external_hit_rejected(const CBMImport *imp, const char *name,
                                         bool enclosing_segment, const cbm_gbuf_node_t *hit) {
    if (!cbm_python_import_path_matches_qn(imp->module_path, name, hit->qualified_name)) {
        return true;
    }
    bool names_module = enclosing_segment || python_is_plain_module_import(imp);
    return names_module && strcmp(hit->label, "Module") != 0 && strcmp(hit->label, "File") != 0;
}

/* Strategy 3 rank of a symbol hit for a Python import of a PROJECT module:
 * 0 = rejected, 1 = admissible, 2 = preferred. A segment that names a module
 * (an enclosing segment, or any segment of a plain `import a.b`) can only be
 * a Module/File/Folder -- `from pkg.openapi.constants import REF_TEMPLATE` is
 * no `FastAPI.openapi` method. Among the rest a hit that spells the import's
 * module chain (`from pkg import Query` -> pkg.param_functions.Query, not a
 * docs example's `Query` class) wins; a hit that does not is still kept,
 * because a project module may re-export a name defined elsewhere
 * (`from pkg.responses import X`, X defined in pkg.sse). */
static int python_internal_hit_rank(const CBMImport *imp, const char *name, bool enclosing_segment,
                                    const cbm_gbuf_node_t *hit) {
    bool names_module = enclosing_segment || python_is_plain_module_import(imp);
    if (names_module && strcmp(hit->label, "Module") != 0 && strcmp(hit->label, "File") != 0 &&
        strcmp(hit->label, "Folder") != 0) {
        return 0;
    }
    return cbm_python_import_path_matches_qn(imp->module_path, name, hit->qualified_name) ? 2 : 1;
}

/* #1934: whether the name-guess import fallbacks -- Strategy 1b (sibling file,
 * whose label filter admits symbols) and Strategy 3 (symbol name) -- may run
 * for imports from this language. A Go import path names a package, never a
 * function, method or field, and every correct Go import resolves in Strategy 1
 * (module path -> the package's Folder node); when that misses the import is
 * external and the correct result is NO edge. The fallback instead bound the
 * last path segment to an arbitrary same-named project symbol (`import
 * "os/exec"` -> a test harness's exec() method). Languages whose import can
 * genuinely name a member (Python `from m import f`, Java `import
 * com.example.Foo`, Rust `use crate::ops::helper`) keep it. */
bool cbm_import_symbol_fallback_allowed(CBMLanguage lang) {
    return lang != CBM_LANG_GO;
}

static const char *path_leaf(const char *path) {
    const char *leaf = path;
    for (const char *p = path; p && *p; p++) {
        if (*p == '/' || *p == '\\') {
            leaf = p + 1;
        }
    }
    return leaf;
}

/* A Python def or class declared inside a function body -- a closure, a
 * decorator's `wrapper`, a test's local class -- is a local of that function:
 * no import can name it. Its QN extends a Function/Method node's
 * (proj.tests.mock_inputs.inner.wrapper.mock_getpass.getpass), which is how it
 * is recognised; the symbol-name fallback bound `import getpass` to exactly
 * that def. Only an enclosing def of the SAME file counts: a package
 * __init__.py function can share a submodule's QN (poetry: layouts/__init__.py
 * `def layout` vs layouts/layout.py `class Layout`). Mirrors
 * cbm_registry_add_lang_in_module, which keeps the same symbols out of the call
 * resolver's short-name index (upstream #1548).
 * A member of a class body (a method, a nested class) is no module attribute
 * either, so no import names it: under a src/ layout the module resolver misses
 * `from pkg import add_resource`, and the fallback bound it to a same-named
 * method of a class in another module of pkg (upstream 8a4016e8, #3549). */
static bool import_candidate_is_python_local(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *cand) {
    const char *qn = cand->qualified_name;
    char scope[CBM_SZ_512];
    size_t len = qn ? strlen(qn) : 0;
    if (!cand->file_path || len == 0 || len >= sizeof(scope) ||
        cbm_language_for_filename(path_leaf(cand->file_path)) != CBM_LANG_PYTHON) {
        return false;
    }
    memcpy(scope, qn, len + SKIP_ONE);
    for (char *dot = strrchr(scope, '.'); dot; dot = strrchr(scope, '.')) {
        *dot = '\0';
        const cbm_gbuf_node_t *outer = cbm_gbuf_find_by_qn(gbuf, scope);
        if (outer && outer->label && outer->file_path &&
            strcmp(outer->file_path, cand->file_path) == 0 &&
            (strcmp(outer->label, "Function") == 0 || strcmp(outer->label, "Method") == 0 ||
             strcmp(outer->label, "Class") == 0)) {
            return true;
        }
    }
    return false;
}

static bool node_in_php_file(const cbm_gbuf_node_t *n) {
    return n && n->file_path && cbm_language_for_filename(path_leaf(n->file_path)) == CBM_LANG_PHP;
}

static bool is_c_family_source(const char *source_rel) {
    if (!source_rel || !source_rel[0]) {
        return false;
    }
    static const char *exts[] = {".c", ".cc", ".cpp", ".cxx", ".c++",
                                 ".h", ".hh", ".hpp", ".hxx", NULL};
    for (const char **ext = exts; *ext; ext++) {
        size_t path_len = strlen(source_rel);
        size_t ext_len = strlen(*ext);
        if (path_len > ext_len && strcmp(source_rel + path_len - ext_len, *ext) == 0) {
            return true;
        }
    }
    return false;
}

/* Directory depth of a repo-relative path: how many directories sit above it. */
static int include_path_depth(const char *path) {
    int depth = 0;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            depth++;
        }
    }
    return depth;
}

/* Total order among nodes whose file path ends with the include path. The
 * by-name hits arrive in graph-buffer order, which cbm_gbuf_canonicalize()
 * makes stable but which is still qualified-name order, not a judgement about
 * which header an include names: `#include <linux/device.h>` must target
 * include/linux/device.h, not tools/virtio/linux/device.h. The include names a
 * file, so a File node outranks a symbol declared in it; among files the least
 * nested path wins, then the smaller path, then the smaller QN — a function of
 * the candidate set alone. */
static bool include_target_outranks(const cbm_gbuf_node_t *cand, const cbm_gbuf_node_t *best) {
    if (!best) {
        return true;
    }
    bool cand_file = strcmp(cand->label, "File") == 0;
    bool best_file = strcmp(best->label, "File") == 0;
    if (cand_file != best_file) {
        return cand_file;
    }
    int cd = include_path_depth(cand->file_path);
    int bd = include_path_depth(best->file_path);
    if (cd != bd) {
        return cd < bd;
    }
    int by_path = strcmp(cand->file_path, best->file_path);
    if (by_path != 0) {
        return by_path < 0;
    }
    return cand->qualified_name && best->qualified_name &&
           strcmp(cand->qualified_name, best->qualified_name) < 0;
}

static const cbm_gbuf_node_t *resolve_exact_file_node(const cbm_pipeline_ctx_t *ctx,
                                                      const char *file_path,
                                                      const char *source_file_qn) {
    if (!ctx || !file_path || !file_path[0]) {
        return NULL;
    }

    const char *leaf = path_leaf(file_path);
    if (!leaf || !leaf[0]) {
        return NULL;
    }

    char stem[PKGMAP_PATH_BUF];
    snprintf(stem, sizeof(stem), "%s", leaf);
    char *last_dot = strrchr(stem, '.');
    if (last_dot && last_dot != stem) {
        *last_dot = '\0';
    }

    const char *names[2] = {stem[0] ? stem : NULL, leaf};
    const cbm_gbuf_node_t *best = NULL;
    for (int ni = 0; ni < 2; ni++) {
        const char *name = names[ni];
        if (!name || !name[0]) {
            continue;
        }

        const cbm_gbuf_node_t **hits = NULL;
        int hit_count = 0;
        if (cbm_gbuf_find_by_name(ctx->gbuf, name, &hits, &hit_count) != 0 || !hits) {
            continue;
        }

        for (int i = 0; i < hit_count; i++) {
            const cbm_gbuf_node_t *cand = hits[i];
            if (!cand || !cand->file_path) {
                continue;
            }

            /* Tie-breaker: Ensure the candidate's actual file_path ends with the
             * specific include path requested (e.g., 'a/util.h' instead of just 'util.h'). */
            if (!ends_with(cand->file_path, file_path)) {
                continue;
            }

            if (!cand->label || !import_targetable_label(cand->label)) {
                continue;
            }
            if (source_file_qn && cand->qualified_name &&
                strcmp(cand->qualified_name, source_file_qn) == 0) {
                continue;
            }
            if (include_target_outranks(cand, best)) {
                best = cand;
            }
        }
    }
    return best;
}

static const cbm_gbuf_node_t *resolve_header_include(const cbm_pipeline_ctx_t *ctx,
                                                     const char *source_rel,
                                                     const char *source_file_qn,
                                                     const char *module_path) {
    /* Whatever its extension: `#include "lapi.c"` and a unity build's .cpp name
     * a file as a header does (upstream e19c8550). */
    if (!is_c_family_source(source_rel)) {
        return NULL;
    }

    /* A dot-relative include ("./x.h", "../c_lsp.h") names a header by its path
     * from the includer's directory: join and collapse the "." / ".." segments
     * once before matching.  The raw spelling ends no file path, so without this
     * the include fell through to module resolution, which matches nothing once
     * relative JS/TS resolution stopped stripping non-JS extensions (48cb94f6). */
    if (module_path[0] == '.' &&
        (module_path[1] == '/' || (module_path[1] == '.' && module_path[2] == '/'))) {
        char *local = cbm_pipeline_normalize_relative_path(source_rel, module_path);
        const cbm_gbuf_node_t *local_hit = resolve_exact_file_node(ctx, local, source_file_qn);
        free(local);
        if (local_hit) {
            return local_hit;
        }
    }

    /* The file of that spelling beside the includer comes first, as for a
     * compiler: hiredis' `#include "dict.c"` is its own dict.c, not the less
     * nested src/dict.c the suffix match below prefers. */
    char spelled[PKGMAP_PATH_BUF];
    int spelled_len = snprintf(spelled, sizeof(spelled), "./%s", module_path);
    if (module_path[0] != '.' && spelled_len > 0 && (size_t)spelled_len < sizeof(spelled)) {
        char *local = cbm_pipeline_normalize_relative_path(source_rel, spelled);
        char *local_qn =
            local ? cbm_pipeline_fqn_compute(ctx->project_name, local, "__file__") : NULL;
        const cbm_gbuf_node_t *beside = local_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, local_qn) : NULL;
        const bool same_path = beside && beside->label && strcmp(beside->label, "File") == 0 &&
                               beside->file_path && strcmp(beside->file_path, local) == 0 &&
                               (!source_file_qn || strcmp(local_qn, source_file_qn) != 0);
        free(local_qn);
        free(local);
        if (same_path) {
            return beside;
        }
    }

    /* Otherwise match the spelling as a path suffix.  resolve_exact_file_node
     * matches by suffix, so this also covers "<includer dir>/<spelling>". */
    const char *base = module_path;
    if (base[0] == '.' && base[1] == '/') {
        base += 2;
    }
    return resolve_exact_file_node(ctx, base, source_file_qn);
}

/* An explicit `./` or `../` path names exactly one location. */
static bool explicit_relative_path(const char *p) {
    return p && (strncmp(p, "./", PAIR_LEN) == 0 || strncmp(p, "../", PAIR_LEN + SKIP_ONE) == 0);
}

/* Resolve a sibling-file import: a bare path/name (no leading "./") that names
 * a file relative to the importer's directory.  This covers build/markup
 * grammars whose import string is a sibling filename or directory rather than a
 * dotted module path:
 *   - SCSS  `@use 'vars'`              → sibling `_vars.scss` (partial underscore)
 *   - Just  `import 'common.just'`     → sibling `common.just`
 *   - BitBake `require mypackage.inc`  → sibling `mypackage.inc`
 *   - Meson `subdir('lib')`            → `lib/meson.build`
 *   - func  `#include "utils.fc"`      → sibling `utils.fc`
 *   - Pony  `use "util"`               → sibling `util.pony`
 * Builds a path relative to source_rel's directory, then looks up the resulting
 * File/Module-node QN (extension is stripped by fqn_module).  Returns a borrowed
 * node or NULL.  Several filename conventions are tried in turn. */
static const cbm_gbuf_node_t *resolve_sibling_file(const cbm_pipeline_ctx_t *ctx,
                                                   const char *source_rel,
                                                   const char *source_file_qn,
                                                   const char *module_path, bool php_only) {
    if (!module_path || !module_path[0]) {
        return NULL;
    }
    /* Directory of the importing file (empty for repo-root files). */
    char *dir = path_dirname(source_rel ? source_rel : "");
    if (!dir) {
        return NULL;
    }

    /* Candidate relative paths, in priority order. */
    char cands[5][PKGMAP_PATH_BUF];
    int ncand = 0;
    const char *base = module_path;
    /* Skip a leading "./". */
    if (base[0] == '.' && base[1] == '/') {
        base += 2;
    }
    /* 1. Direct sibling: dir/<module_path>. */
    snprintf(cands[ncand++], PKGMAP_PATH_BUF, "%s%s%s", dir, dir[0] ? "/" : "", base);
    /* 2. SCSS partial: dir/[subdir/]_<basename>.scss (underscore-prefixed). */
    {
        const char *slash = strrchr(base, '/');
        const char *bn = slash ? slash + 1 : base;
        char *dpart = slash ? cbm_strndup(base, (size_t)(slash - base)) : strdup("");
        if (dpart && bn[0] != '_') {
            snprintf(cands[ncand++], PKGMAP_PATH_BUF, "%s%s%s%s_%s.scss", dir, dir[0] ? "/" : "",
                     dpart[0] ? dpart : "", dpart[0] ? "/" : "", bn);
        }
        free(dpart);
    }
    /* 3. Meson subdir: dir/<module_path>/meson.build. */
    snprintf(cands[ncand++], PKGMAP_PATH_BUF, "%s%s%s/meson.build", dir, dir[0] ? "/" : "", base);
    /* 4. Basename sibling: dir/<basename(module_path)>.  Covers include paths
     *    that carry a non-relative prefix (Hyprlang `source = ~/.config/.../x.conf`,
     *    absolute include paths) but reference a file sitting beside the importer.
     *    An explicit `./` or `../` path names one location, which Strategy 1c
     *    resolves exactly; its basename beside the importer is another file
     *    (upstream 2d06fe30, #2797: `import ../gone/values.nix` bound the
     *    importer's own checks/values.nix). */
    if (!explicit_relative_path(module_path)) {
        const char *slash = strrchr(base, '/');
        if (slash && slash[1]) {
            snprintf(cands[ncand++], PKGMAP_PATH_BUF, "%s%s%s", dir, dir[0] ? "/" : "", slash + 1);
        }
    }

    const cbm_gbuf_node_t *found = NULL;
    for (int i = 0; i < ncand; i++) {
        char *qn = cbm_pipeline_fqn_module(ctx->project_name, cands[i]);
        if (!qn) {
            continue;
        }
        const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(ctx->gbuf, qn);
        free(qn);
        if (n && (!php_only || node_in_php_file(n)) && import_targetable_label(n->label) &&
            (!source_file_qn || !n->qualified_name ||
             strcmp(n->qualified_name, source_file_qn) != 0)) {
            found = n;
            break;
        }
    }
    free(dir);
    return found;
}

/* The File an explicit relative import (`./x`, `../x`) names exactly, for files
 * whose File QN differs from the module QN Strategy 1 tries
 * (`../styles/global.css`, `../layouts/Layout.astro`; upstream c1e2414f, #2558).
 * cbm_pipeline_normalize_relative_path refuses a path above the repository
 * root, and php_only is honoured like every other strategy (upstream
 * 0baad945). Never the importer itself. */
static const cbm_gbuf_node_t *resolve_relative_file(const cbm_pipeline_ctx_t *ctx,
                                                    const char *source_rel,
                                                    const char *source_file_qn,
                                                    const char *module_path, bool php_only) {
    if (!source_rel || !explicit_relative_path(module_path)) {
        return NULL;
    }
    char *path = cbm_pipeline_normalize_relative_path(source_rel, module_path);
    if (!path) {
        return NULL;
    }
    char *qn = cbm_pipeline_fqn_compute(ctx->project_name, path, "__file__");
    free(path);
    const cbm_gbuf_node_t *file = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    free(qn);
    if (!file || (php_only && !node_in_php_file(file)) ||
        (source_file_qn && file->qualified_name &&
         strcmp(file->qualified_name, source_file_qn) == 0)) {
        return NULL;
    }
    return file;
}

/* The repository path an explicit relative import (`./x`, `../x`) names,
 * written into `out`. cbm_pipeline_normalize_relative_path refuses a path
 * above the repository root. False when there is none. */
static bool relative_import_path(const char *source_rel, const char *module_path, char *out,
                                 size_t cap) {
    out[0] = '\0';
    if (!source_rel || !module_path) {
        return false;
    }
    char *path = cbm_pipeline_normalize_relative_path(source_rel, module_path);
    if (!path) {
        return false;
    }
    int n = snprintf(out, cap, "%s", path);
    free(path);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* ── Python packages (fork-side) ──────────────────────────────────── */

static bool node_is_module_like(const cbm_gbuf_node_t *n) {
    return n && n->label &&
           (strcmp(n->label, "Module") == 0 || strcmp(n->label, "File") == 0 ||
            strcmp(n->label, "Folder") == 0);
}

/* The File node of `<dir>/__init__.py`, or NULL when `dir` is no package. */
static const cbm_gbuf_node_t *python_package_init(const cbm_pipeline_ctx_t *ctx, const char *dir,
                                                  size_t dir_len) {
    char path[PKGMAP_PATH_BUF];
    int n = snprintf(path, sizeof(path), "%.*s/__init__.py", (int)dir_len, dir);
    if (dir_len == 0 || n < 0 || (size_t)n >= sizeof(path)) {
        return NULL;
    }
    char *qn = cbm_pipeline_fqn_compute(ctx->project_name, path, "__file__");
    const cbm_gbuf_node_t *file = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    free(qn);
    return file;
}

/* The packages one lookup has visited: a cycle ends there, and so does a chain
 * longer than any real one. */
enum { PY_REEXPORT_MAX = 32 };
typedef struct {
    const cbm_gbuf_node_t *packages[PY_REEXPORT_MAX];
    int count;
} py_reexport_walk_t;

/* The local name an IMPORTS edge binds. */
static std::string import_edge_name(const cbm_gbuf_edge_t *edge) {
    static const char key[] = "\"local_name\":\"";
    const char *value = edge->properties_json ? strstr(edge->properties_json, key) : NULL;
    if (!value) {
        return {};
    }
    value += sizeof(key) - SKIP_ONE;
    return std::string(value, strcspn(value, "\""));
}

static const cbm_gbuf_node_t *find_member_node(const cbm_pipeline_ctx_t *ctx,
                                               const cbm_gbuf_node_t *owner,
                                               const std::string &name) {
    return cbm_gbuf_find_by_qn(ctx->gbuf,
                               (std::string(owner->qualified_name) + "." + name).c_str());
}

/* What `from <package> import <name>` names when the package does not define
 * `name` itself: the re-export in its `__init__.py`. The re-exports are that
 * file's IMPORTS edges, resolved before any other file's
 * (cbm_pipeline_import_order) and present for unchanged files on incremental
 * runs. `from .x import name` and `from .x import y as name` bind `name`
 * itself. A star import binds only the name of the module it reads, so a name
 * nothing binds is looked up in the modules the file imports. Two different
 * answers are none. */
static const cbm_gbuf_node_t *python_reexport(const cbm_pipeline_ctx_t *ctx,
                                              const cbm_gbuf_node_t *package, const char *name,
                                              py_reexport_walk_t *walk) {
    const cbm_gbuf_node_t *init =
        package->file_path
            ? python_package_init(ctx, package->file_path, strlen(package->file_path))
            : NULL;
    for (int i = 0; i < walk->count; i++) {
        if (walk->packages[i] == package) {
            return NULL;
        }
    }
    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    if (!init || walk->count >= PY_REEXPORT_MAX ||
        cbm_gbuf_find_edges_by_source_type(ctx->gbuf, init->id, "IMPORTS", &edges, &edge_count) !=
            0) {
        return NULL;
    }
    walk->packages[walk->count++] = package;

    bool bound = false;
    for (int i = 0; i < edge_count; i++) {
        bound = bound || import_edge_name(edges[i]) == name;
    }
    const cbm_gbuf_node_t *found = NULL;
    for (int i = 0; i < edge_count; i++) {
        const std::string local = import_edge_name(edges[i]);
        const cbm_gbuf_node_t *hit = cbm_gbuf_find_by_id(ctx->gbuf, edges[i]->target_id);
        if (!hit || (bound && local != name)) {
            continue;
        }
        if (strcmp(hit->label, "Folder") == 0) {
            /* `from pkg.mod import *` stops at the Folder of pkg. */
            const cbm_gbuf_node_t *module = find_member_node(ctx, hit, local);
            hit = node_is_module_like(module) ? module : hit;
        }
        const char *leaf = import_last_segment(hit->qualified_name);
        if (!bound || (node_is_module_like(hit) && strcmp(leaf, name) != 0)) {
            /* `hit` is the module `name` comes from, not `name`. */
            if (!node_is_module_like(hit) || (!bound && local != leaf)) {
                continue;
            }
            const cbm_gbuf_node_t *def = find_member_node(ctx, hit, name);
            if (!def && strcmp(hit->label, "Folder") == 0) {
                def = python_reexport(ctx, hit, name, walk);
            }
            bool names_def =
                def && !node_is_module_like(def) && import_targetable_label(def->label);
            hit = names_def ? def : NULL;
        }
        if (found && hit && hit != found) {
            return NULL;
        }
        found = hit ? hit : found;
    }
    return found;
}

void cbm_pipeline_link_import_package(const cbm_pipeline_ctx_t *ctx,
                                      const cbm_gbuf_node_t *source_file, const char *source_rel,
                                      const CBMImport *imp, const cbm_gbuf_node_t *target) {
    const char *path = imp->module_path;
    const char *leaf_dot = strrchr(path, '.');
    if (path[0] == '.' || !leaf_dot || node_is_module_like(target) ||
        cbm_language_for_filename(path_leaf(source_rel)) != CBM_LANG_PYTHON) {
        return;
    }
    /* The resolver drops the imported name itself. */
    char *qn = cbm_pipeline_resolve_module(ctx, source_rel, path);
    const cbm_gbuf_node_t *package = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    free(qn);
    if (package && package->label && strcmp(package->label, "Folder") == 0 &&
        find_member_node(ctx, package, leaf_dot + SKIP_ONE) != target) {
        const std::string module(path, (size_t)(leaf_dot - path));
        char escaped[CBM_SZ_256];
        cbm_json_escape(escaped, sizeof(escaped), module.c_str());
        const std::string props = "{\"local_name\":\"" + std::string(escaped) + "\"}";
        cbm_gbuf_insert_edge(ctx->gbuf, source_file->id, package->id, "IMPORTS", props.c_str());
    }
}

/* 0 for any file but a package's `__init__.py`, which ranks by its depth. */
static int python_package_rank(const cbm_file_info_t *file) {
    const char *rel = file->rel_path;
    if (file->language != CBM_LANG_PYTHON || !rel || strcmp(path_leaf(rel), "__init__.py") != 0) {
        return 0;
    }
    return SKIP_ONE + (int)std::count(rel, rel + strlen(rel), '/');
}

/* The package that an import in package `dir` takes a name from: `from a.b
 * import x` arrives as "a.b.x". CBM_NOT_FOUND when that is no package of
 * `packages` (dotted name -> index): a module gives its names itself. */
static int python_imported_package(const std::unordered_map<std::string, int> &packages,
                                   const std::string &dir, const char *module_path) {
    std::string name = module_path;
    size_t dots = name.find_first_not_of('.');
    if (dots == std::string::npos) {
        return CBM_NOT_FOUND;
    }
    if (dots > 0) { /* relative: one dot is the package itself */
        std::string base = dir;
        for (size_t up = SKIP_ONE; up < dots; up++) {
            size_t cut = base.rfind('.');
            base.resize(cut == std::string::npos ? 0 : cut);
        }
        name = (base.empty() ? "" : base + ".") + name.substr(dots);
    }
    size_t cut = name.rfind('.');
    auto it = packages.find(cut == std::string::npos ? name : name.substr(0, cut));
    return it == packages.end() ? CBM_NOT_FOUND : it->second;
}

/* Move the packages at the front of `order` behind the ones they import from.
 * A cycle is entered where the given order enters it. */
static void python_order_packages(const cbm_file_info_t *files, CBMFileResult *const *results,
                                  int *order, int count) {
    std::vector<std::string> dirs((size_t)count);
    std::unordered_map<std::string, int> packages;
    for (int k = 0; k < count; k++) {
        const char *rel = files[order[k]].rel_path;
        const char *leaf = path_leaf(rel);
        std::string dir(rel, leaf > rel ? (size_t)(leaf - rel - SKIP_ONE) : 0);
        std::replace(dir.begin(), dir.end(), '/', '.');
        dirs[(size_t)k] = dir;
        packages.emplace(dir, k);
    }
    for (int k = 0; k < count; k++) { /* below a source root: `src.click.x` is `click.x` */
        const std::string &dir = dirs[(size_t)k];
        size_t top = 0;
        for (size_t dot = dir.rfind('.'); dot != std::string::npos && dot > 0;
             dot = dir.rfind('.', dot - SKIP_ONE)) {
            if (!packages.count(dir.substr(0, dot))) {
                top = dot + SKIP_ONE;
                break;
            }
        }
        packages.emplace(dir.substr(top), k);
    }
    std::vector<int> sorted;
    std::vector<char> seen((size_t)count, 0);
    std::vector<std::pair<int, int>> stack; /* package, next import */
    for (int first = 0; first < count; first++) {
        if (seen[(size_t)first]) {
            continue;
        }
        seen[(size_t)first] = 1;
        stack.push_back({first, 0});
        while (!stack.empty()) {
            auto &[k, next] = stack.back();
            const CBMFileResult *result = results[order[k]];
            if (!result || next >= result->imports.count) {
                sorted.push_back(order[k]);
                stack.pop_back();
                continue;
            }
            const char *path = result->imports.items[next++].module_path;
            int from =
                path ? python_imported_package(packages, dirs[(size_t)k], path) : CBM_NOT_FOUND;
            if (from >= 0 && !seen[(size_t)from]) {
                seen[(size_t)from] = 1;
                stack.push_back({from, 0});
            }
        }
    }
    std::copy(sorted.begin(), sorted.end(), order);
}

int *cbm_pipeline_import_order(const cbm_file_info_t *files, int file_count,
                               CBMFileResult *const *results) {
    int *order = file_count > 0 ? (int *)malloc((size_t)file_count * sizeof(int)) : NULL;
    if (!order) {
        return NULL;
    }
    for (int i = 0; i < file_count; i++) {
        order[i] = i;
    }
    std::stable_sort(order, order + file_count, [files](int a, int b) {
        return python_package_rank(&files[a]) > python_package_rank(&files[b]);
    });
    int packages = 0;
    while (packages < file_count && python_package_rank(&files[order[packages]]) > 0) {
        packages++;
    }
    if (results) {
        python_order_packages(files, results, order, packages);
    }
    return order;
}

/* Python/TS from-import of a MEMBER: module_path is often "pkg.mod.symbol"
 * while module resolution lands on the Module node "pkg.mod". Prefer the
 * member Function/Class when it exists — required for `from M import f as g`
 * so a later `g()` can import_map to f, because the local name (g) differs
 * from the def name (f) and the Module node carries neither. Only retarget
 * when the module's own last segment is NOT the symbol (otherwise "pkg.mod"
 * already IS the thing named) and the member is a real definition, never
 * another Module/File.
 * A Python package import (`from pkg import X`) resolves to the package's
 * Folder, while X is defined in pkg/__init__.py under the package scope
 * `pkg.X` (upstream 132ded8c: package symbols resolve under their package).
 * Prefer that member the same way, and after it the definition the package
 * re-exports as X (python_reexport). */
static const cbm_gbuf_node_t *prefer_import_member(const cbm_pipeline_ctx_t *ctx,
                                                   const char *source_rel, const CBMImport *imp,
                                                   const cbm_gbuf_node_t *target, bool php_only) {
    bool python_package =
        target->label && strcmp(target->label, "Folder") == 0 &&
        cbm_language_for_filename(path_leaf(source_rel ? source_rel : "")) == CBM_LANG_PYTHON;
    if (!target->label || (strcmp(target->label, "Module") != 0 &&
                           strcmp(target->label, "File") != 0 && !python_package)) {
        return target;
    }
    char symbuf[256];
    const char *sym = import_candidate_symbol(imp->module_path, symbuf, sizeof(symbuf));
    if (!sym || !sym[0] || strcmp(sym, "*") == 0) {
        return target;
    }
    const char *mod_tail =
        import_last_segment(target->qualified_name ? target->qualified_name : "");
    if (mod_tail && strcmp(mod_tail, sym) == 0) {
        return target;
    }
    char member_qn[CBM_SZ_512];
    snprintf(member_qn, sizeof(member_qn), "%s.%s", target->qualified_name, sym);
    const cbm_gbuf_node_t *member = cbm_gbuf_find_by_qn(ctx->gbuf, member_qn);
    if (member && (!php_only || node_in_php_file(member)) &&
        import_targetable_label(member->label) && strcmp(member->label, "Module") != 0 &&
        strcmp(member->label, "File") != 0) {
        return member;
    }
    if (python_package && !member) {
        py_reexport_walk_t walk = {};
        const cbm_gbuf_node_t *exported = python_reexport(ctx, target, sym, &walk);
        return exported ? exported : target;
    }
    return target;
}

/* A Python import whose first segment is a top-level package below a source
 * root (`src/click/`, or `tests/` on sys.path): Strategy 1 reads the path from
 * the repository root and misses it. The one Folder of that name with an
 * `__init__.py` whose parent directory has none is the package; several are no
 * answer, and neither is a member the package does not export. */
static const cbm_gbuf_node_t *resolve_python_source_root(const cbm_pipeline_ctx_t *ctx,
                                                         const char *source_rel,
                                                         const CBMImport *imp) {
    const char *path = imp->module_path;
    size_t seg_len = strcspn(path, ".");
    char name[CBM_SZ_256];
    if (seg_len == 0 || seg_len >= sizeof(name)) {
        return NULL; /* relative */
    }
    memcpy(name, path, seg_len);
    name[seg_len] = '\0';
    const cbm_gbuf_node_t **hits = NULL;
    int hit_count = 0;
    if (cbm_gbuf_find_by_name(ctx->gbuf, name, &hits, &hit_count) != 0 || !hits) {
        return NULL;
    }
    const cbm_gbuf_node_t *package = NULL;
    for (int i = 0; i < hit_count; i++) {
        const char *dir = hits[i]->file_path;
        const char *slash = dir ? strrchr(dir, '/') : NULL;
        if (!hits[i]->label || strcmp(hits[i]->label, "Folder") != 0 || !slash ||
            !python_package_init(ctx, dir, strlen(dir)) ||
            python_package_init(ctx, dir, (size_t)(slash - dir))) {
            continue;
        }
        if (package) {
            return NULL;
        }
        package = hits[i];
    }
    if (!package || !path[seg_len]) {
        return package;
    }
    char qn[CBM_SZ_512];
    int n = snprintf(qn, sizeof(qn), "%s%s", package->qualified_name, path + seg_len);
    if (n < 0 || (size_t)n >= sizeof(qn)) {
        return NULL;
    }
    const cbm_gbuf_node_t *exact = cbm_gbuf_find_by_qn(ctx->gbuf, qn);
    if (exact) {
        bool named =
            node_is_module_like(exact) || (import_targetable_label(exact->label) &&
                                           !import_candidate_is_python_local(ctx->gbuf, exact));
        return named ? exact : NULL;
    }
    *strrchr(qn, '.') = '\0';
    const cbm_gbuf_node_t *owner = cbm_gbuf_find_by_qn(ctx->gbuf, qn);
    const cbm_gbuf_node_t *member = node_is_module_like(owner)
                                        ? prefer_import_member(ctx, source_rel, imp, owner, false)
                                        : NULL;
    return member != owner ? member : NULL;
}

/* ── ECMAScript import specifiers (upstream 18629353) ─────────────── */

/* Importing-file languages whose imports are ECMAScript module specifiers:
 * the script languages and the markup hosts that embed their scripts. */
static bool es_module_importer(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
    case CBM_LANG_HTML:
    case CBM_LANG_VUE:
    case CBM_LANG_SVELTE:
    case CBM_LANG_ASTRO:
        return true;
    default:
        return false;
    }
}

/* Node's built-in modules and their documented sub-paths, which a bare
 * specifier names without the `node:` scheme. */
static bool node_builtin_module(const char *spec) {
    static const char builtins[] =
        "|assert|assert/strict|async_hooks|buffer|child_process|cluster|console|constants|crypto"
        "|dgram|diagnostics_channel|dns|dns/promises|domain|events|fs|fs/promises|http|http2"
        "|https|inspector|inspector/promises|module|net|os|path|path/posix|path/win32|perf_hooks"
        "|process|punycode|querystring|readline|readline/promises|repl|stream|stream/consumers"
        "|stream/promises|stream/web|string_decoder|sys|timers|timers/promises|tls|trace_events"
        "|tty|url|util|util/types|v8|vm|wasi|worker_threads|zlib|";
    char key[CBM_SZ_64];
    int n = snprintf(key, sizeof(key), "|%s|", spec);
    return n > 0 && (size_t)n < sizeof(key) && strstr(builtins, key) != NULL;
}

/* `node:fs`, `npm:x`, `jsr:@std/path`, `https://...`: a URL scheme names no
 * file of the tree. Two characters at least, so a drive letter never counts. */
static bool es_specifier_has_scheme(const char *spec) {
    if (!isalpha((unsigned char)spec[0])) {
        return false;
    }
    size_t i = SKIP_ONE;
    while (isalnum((unsigned char)spec[i]) || spec[i] == '+' || spec[i] == '-' || spec[i] == '.') {
        i++;
    }
    return spec[i] == ':' && i >= PAIR_LEN;
}

/* The package a bare specifier names, `@scope/name` or `name`, without its
 * sub-path. False when the specifier has no package shape. */
static bool es_specifier_package(const char *spec, char *out, size_t cap) {
    if (spec[0] == '\0' || spec[0] == '/' || spec[0] == '.' || spec[0] == '#') {
        return false;
    }
    const char *end = strchr(spec, '/');
    if (spec[0] == '@') {
        if (!end || end[SKIP_ONE] == '\0') {
            return false;
        }
        end = strchr(end + SKIP_ONE, '/');
    }
    size_t len = end ? (size_t)(end - spec) : strlen(spec);
    if (len == 0 || len >= cap) {
        return false;
    }
    memcpy(out, spec, len);
    out[len] = '\0';
    return true;
}

typedef enum {
    ES_SPECIFIER_OTHER = 0, /* a bare specifier without evidence either way */
    ES_SPECIFIER_TREE_PATH, /* one file of the tree */
    ES_SPECIFIER_EXTERNAL,  /* a module outside the tree */
} es_specifier_t;

/* A bundler query on the basename (`./worker.ts?worker`, `~/a.svg?raw`) is
 * no part of the path; a `?` in a folder name is. */
static void cut_basename_query(char *path) {
    char *slash = strrchr(path, '/');
    char *query = strchr(slash ? slash + SKIP_ONE : path, '?');
    if (query) {
        *query = '\0';
    }
}

/* What an ES import specifier names. TREE_PATH: one file of the tree, by an
 * explicit relative path or a tsconfig/jsconfig alias (paths or baseUrl),
 * read as cbm_pipeline_resolve_module reads them; `path` receives that
 * repository path (empty when it has none). EXTERNAL: a module outside the
 * tree, by a URL scheme (checked before the aliases, whose baseUrl rule would
 * read `node:fs/promises` as a path), a Node builtin or a registry dependency
 * some package.json declares, unless a package of the tree has that name.
 * OTHER: a bare specifier without such evidence (a bundler's module
 * directories can still make it a project path). */
static es_specifier_t es_specifier_kind(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                        const char *spec, char *path, size_t cap) {
    path[0] = '\0';
    if (explicit_relative_path(spec) || strcmp(spec, ".") == 0 || strcmp(spec, "..") == 0) {
        if (relative_import_path(source_rel, spec, path, cap)) {
            cut_basename_query(path);
        }
        return ES_SPECIFIER_TREE_PATH;
    }
    if (es_specifier_has_scheme(spec)) {
        return ES_SPECIFIER_EXTERNAL;
    }
    if (ctx->path_aliases && source_rel) {
        const cbm_path_alias_map_t *amap =
            cbm_path_alias_find_for_file(ctx->path_aliases, source_rel);
        char *aliased = amap ? cbm_path_alias_resolve(amap, spec) : NULL;
        if (aliased) {
            int n = snprintf(path, cap, "%s", aliased);
            free(aliased);
            if (n < 0 || (size_t)n >= cap) {
                path[0] = '\0';
            }
            cut_basename_query(path);
            return ES_SPECIFIER_TREE_PATH;
        }
    }
    char package[PKGMAP_PATH_BUF];
    if (!es_specifier_package(spec, package, sizeof(package))) {
        return ES_SPECIFIER_OTHER;
    }
    const CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (pkgmap && cbm_ht_has(pkgmap, package)) {
        return ES_SPECIFIER_OTHER; /* a package of the tree */
    }
    if (node_builtin_module(spec) || pkgmap_declares_npm_dependency(pkgmap, package)) {
        return ES_SPECIFIER_EXTERNAL;
    }
    return ES_SPECIFIER_OTHER;
}

/* The Module a module loader finds for `path`: path plus a script
 * extension, then path/index plus one. Looked up by the Module node's name,
 * which is its file path, so a directory whose QN segment is not its name
 * (`.vitepress` keeps its dot in the path, not in the Module QN) resolves
 * too. */
static const cbm_gbuf_node_t *es_module_for_path(const cbm_pipeline_ctx_t *ctx, const char *path) {
    static const char suffixes[] = ".ts|.tsx|.mts|.cts|.js|.jsx|.mjs|.cjs|/index.ts|/index.tsx|/"
                                   "index.js|/index.jsx|/index.mjs";
    char candidate[PKGMAP_PATH_BUF];
    for (const char *s = suffixes; *s;) {
        const char *bar = strchr(s, '|');
        int slen = bar ? (int)(bar - s) : (int)strlen(s);
        int w = snprintf(candidate, sizeof(candidate), "%s%.*s", path, slen, s);
        s = bar ? bar + SKIP_ONE : s + slen;
        if (w <= 0 || (size_t)w >= sizeof(candidate)) {
            continue;
        }
        const cbm_gbuf_node_t **hits = NULL;
        int count = 0;
        if (cbm_gbuf_find_by_name(ctx->gbuf, candidate, &hits, &count) != 0 || !hits) {
            continue;
        }
        for (int h = 0; h < count; h++) {
            const cbm_gbuf_node_t *n = hits[h];
            if (n && n->label && strcmp(n->label, "Module") == 0 && n->file_path &&
                strcmp(n->file_path, candidate) == 0) {
                return n;
            }
        }
    }
    return NULL;
}

/* The node of the one file an ES tree-path specifier names at `path`, once
 * Strategy 1 found none: for an explicit relative path, the module of the
 * file at exactly that path (`./App.vue`, whose Module QN drops the
 * extension Strategy 1 keeps) or that file's File node (Strategy 1c); then,
 * for any tree path, the module a loader finds for it by extension or index
 * file. Nothing else. */
static const cbm_gbuf_node_t *resolve_es_tree_file(const cbm_pipeline_ctx_t *ctx,
                                                   const char *source_rel,
                                                   const char *source_file_qn, const CBMImport *imp,
                                                   const char *path) {
    if (!path[0]) {
        return NULL;
    }
    if (explicit_relative_path(imp->module_path)) {
        const cbm_gbuf_node_t *sibling =
            resolve_sibling_file(ctx, source_rel, source_file_qn, imp->module_path, false);
        if (sibling && sibling->file_path && strcmp(sibling->file_path, path) == 0) {
            return sibling;
        }
        const cbm_gbuf_node_t *file =
            resolve_relative_file(ctx, source_rel, source_file_qn, imp->module_path, false);
        if (file) {
            return file;
        }
    }
    const cbm_gbuf_node_t *module = es_module_for_path(ctx, path);
    return module ? prefer_import_member(ctx, source_rel, imp, module, false) : NULL;
}

/* The first import-targetable node the module path in `work` names, trying
 * successively shorter parent paths while a cut keeps at least `keep` bytes
 * (Strategy 4 below, and the Rust crate tree). rust_tree: `work` is a
 * repository path inside a Rust crate, naming work.rs or work/mod.rs
 * directly, so no module resolver is involved. */
static const cbm_gbuf_node_t *resolve_module_prefixes(const cbm_pipeline_ctx_t *ctx,
                                                      const char *source_rel,
                                                      const char *source_file_qn, char *work,
                                                      size_t keep, bool rust_tree, bool php_only) {
    for (;;) {
        for (int form = 0; form < (rust_tree ? PAIR_LEN : SKIP_ONE); form++) {
            char mod_rs[PKGMAP_PATH_BUF];
            int len = form ? snprintf(mod_rs, sizeof(mod_rs), "%s/mod", work) : 0;
            if (len < 0 || (size_t)len >= sizeof(mod_rs)) {
                continue;
            }
            const char *path = form ? mod_rs : work;
            char *rqn = rust_tree ? cbm_pipeline_fqn_module(ctx->project_name, path)
                                  : cbm_pipeline_resolve_module(ctx, source_rel, path);
            const cbm_gbuf_node_t *n = rqn ? cbm_gbuf_find_by_qn(ctx->gbuf, rqn) : NULL;
            free(rqn);
            if (n && (!php_only || node_in_php_file(n)) && import_targetable_label(n->label) &&
                (!source_file_qn || !n->qualified_name ||
                 strcmp(n->qualified_name, source_file_qn) != 0)) {
                return n;
            }
        }
        char *sl = strrchr(work, '/');
        if (!sl || (size_t)(sl - work) < keep) {
            return NULL;
        }
        *sl = '\0';
    }
}

/* ── Rust `use` paths resolve inside one crate ─────────────────────── */

/* A Rust `use` path names an item of exactly one crate: `crate::` is the
 * importing crate's root module, `self::`/`super::` are relative to the
 * importing file's module, a workspace member's crate name is that member, a
 * child module of the importing module is that module, and anything else
 * (std, core, a dependency) is outside the repository. The generic strategies
 * below instead matched the last segment against every same-named definition
 * in the project and took the smallest QN: in a Cargo workspace,
 * `crate::util::helper` bound a SIBLING crate's util::helper, and
 * `serde_json::json` bound the project's own `json` function. The crate of a
 * file is its nearest Cargo.toml; without one the generic strategies stay. */

enum {
    RUST_USE_MAX_SEGS = 64,
    RUST_USE_CANDS = 8,
    RUST_RS_EXT_LEN = 3,       /* strlen(".rs") */
    RUST_MOD_TAIL_LEN = 4,     /* strlen("/mod") */
    RUST_KEYWORD_LEN = 3,      /* strlen("pub") == strlen("use") */
    RUST_SELF_LEN = 4,         /* strlen("self") */
    RUST_NON_ASCII_MIN = 0x80, /* identifiers admit any byte >= 0x80 */
};

typedef enum {
    RUST_USE_UNSCOPED = 0, /* no crate known for the importer: generic strategies */
    RUST_USE_NO_TARGET,    /* an external crate, or a path above the crate root */
    RUST_USE_CRATE,        /* a workspace crate itself (`use foo;`, `use foo::*;`) */
    RUST_USE_SCOPED,       /* resolved inside one crate's module tree */
} rust_use_kind_t;

typedef struct {
    char buf[PKGMAP_PATH_BUF]; /* the segments, NUL-separated */
    const char *seg[RUST_USE_MAX_SEGS];
    int n;
    bool glob;   /* trailing `::*` */
    bool global; /* leading `::`: an extern crate */
} rust_path_t;

typedef struct {
    const char *name; /* a written segment of the path */
    size_t mod_len;   /* bytes of the path naming the modules above it */
    int nmod;         /* segments in those bytes */
} rust_cand_t;

typedef struct {
    rust_path_t p;
    char root[PKGMAP_PATH_BUF]; /* module root of the crate target ("crates/x/src") */
    char path[PKGMAP_PATH_BUF]; /* module path inside root, '/'-joined, written segments last */
    bool has_leaf;              /* cands[0] is the named item (no glob) */
    rust_cand_t cands[RUST_USE_CANDS]; /* the written segments, innermost first */
    int ncands;
    int from;            /* the first written segment: p.seg[from..n) */
    size_t base_len;     /* bytes of path naming the module it is looked up in */
    bool source_is_root; /* the importing file is the root file of its crate */
} rust_use_t;

static bool rust_ident_byte(unsigned char c) {
    return isalnum(c) || c == '_' || c >= RUST_NON_ASCII_MIN;
}

static const char *rust_skip_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

/* Skip a `pub`, `pub(crate)`, `pub(in path)` visibility and a `use` keyword
 * that an import's text may still carry. */
static const char *rust_skip_use_prefix(const char *p) {
    p = rust_skip_ws(p);
    if (strncmp(p, "pub", RUST_KEYWORD_LEN) == 0 &&
        !rust_ident_byte((unsigned char)p[RUST_KEYWORD_LEN])) {
        p = rust_skip_ws(p + RUST_KEYWORD_LEN);
        if (*p == '(') {
            const char *close = strchr(p, ')');
            p = close ? rust_skip_ws(close + SKIP_ONE) : p;
        }
    }
    if (strncmp(p, "use", RUST_KEYWORD_LEN) == 0 && isspace((unsigned char)p[RUST_KEYWORD_LEN])) {
        p = rust_skip_ws(p + RUST_KEYWORD_LEN);
    }
    return p;
}

/* The written path of an import as text: a group `a::{B, C}` stands for its
 * first member (as import_candidate_symbol does), ` as alias` is dropped. */
static bool rust_path_text(const char *module_path, char *out, size_t outsz) {
    const char *p = rust_skip_use_prefix(module_path);
    const char *brace = strchr(p, '{');
    int n;
    if (!brace) {
        n = snprintf(out, outsz, "%s", p);
    } else {
        const char *m = rust_skip_ws(brace + SKIP_ONE);
        size_t mlen = strcspn(m, ",}{");
        while (mlen > 0 &&
               (isspace((unsigned char)m[mlen - SKIP_ONE]) || m[mlen - SKIP_ONE] == ':')) {
            mlen--;
        }
        bool self_member = mlen == RUST_SELF_LEN && strncmp(m, "self", RUST_SELF_LEN) == 0;
        if (mlen == 0 || self_member) {
            n = snprintf(out, outsz, "%.*s", (int)(brace - p), p);
        } else {
            n = snprintf(out, outsz, "%.*s%.*s", (int)(brace - p), p, (int)mlen, m);
        }
    }
    if (n < 0 || (size_t)n >= outsz) {
        return false;
    }
    char *as = strstr(out, " as ");
    if (as) {
        *as = '\0';
    }
    return true;
}

/* Split a Rust use path into its segments. False when the text is no plain
 * path (an unparsed form keeps the generic strategies). */
static bool rust_path_split(const char *module_path, rust_path_t *out) {
    memset(out, 0, sizeof(*out));
    if (!module_path || !rust_path_text(module_path, out->buf, sizeof(out->buf))) {
        return false;
    }
    char *p = (char *)rust_skip_ws(out->buf);
    size_t len = strlen(p);
    while (len > 0 && (isspace((unsigned char)p[len - SKIP_ONE]) || p[len - SKIP_ONE] == ':')) {
        p[--len] = '\0';
    }
    if (len > 0 && p[len - SKIP_ONE] == '*') {
        out->glob = true;
        p[--len] = '\0';
        while (len > 0 && (isspace((unsigned char)p[len - SKIP_ONE]) || p[len - SKIP_ONE] == ':')) {
            p[--len] = '\0';
        }
    }
    if (p[0] == ':' && p[SKIP_ONE] == ':') {
        out->global = true;
        p += PAIR_LEN;
    }
    while (*p) {
        p = (char *)rust_skip_ws(p);
        if (strncmp(p, "r#", PAIR_LEN) == 0) {
            p += PAIR_LEN;
        }
        char *start = p;
        while (rust_ident_byte((unsigned char)*p)) {
            p++;
        }
        char *end = p;
        p = (char *)rust_skip_ws(p);
        if (end == start || out->n >= RUST_USE_MAX_SEGS) {
            return false;
        }
        if (*p == ':' && p[SKIP_ONE] == ':') {
            p += PAIR_LEN;
        } else if (*p) {
            return false;
        }
        *end = '\0';
        out->seg[out->n++] = start;
    }
    return out->n > 0;
}

/* Whether the graph has a File node for the repository path dir/name. */
static bool rust_file_indexed(const cbm_pipeline_ctx_t *ctx, const char *dir, const char *name) {
    char rel[PKGMAP_PATH_BUF];
    int n = snprintf(rel, sizeof(rel), "%s%s%s", dir, dir[0] ? "/" : "", name);
    if (n <= 0 || (size_t)n >= sizeof(rel)) {
        return false;
    }
    char *qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
    const bool found = qn && cbm_gbuf_find_by_qn(ctx->gbuf, qn);
    free(qn);
    return found;
}

/* The directory of the nearest Cargo.toml above source_rel ("" = the
 * repository root). False when no manifest is indexed above the file. */
static bool rust_crate_dir(const cbm_pipeline_ctx_t *ctx, const char *source_rel, char *out,
                           size_t outsz) {
    int n = snprintf(out, outsz, "%s", source_rel);
    if (n < 0 || (size_t)n >= outsz) {
        return false;
    }
    for (;;) {
        char *slash = strrchr(out, '/');
        if (slash) {
            *slash = '\0';
        } else {
            out[0] = '\0';
        }
        if (rust_file_indexed(ctx, out, "Cargo.toml")) {
            return true;
        }
        if (!slash) {
            return false;
        }
    }
}

/* The module root of the crate target holding source_rel in the package at
 * crate_dir. *is_root: source_rel is the crate root itself, so its own module
 * path is empty.
 *
 * It is src/ for the library and the main binary, and crate_dir for a package
 * whose lib.rs or main.rs stands beside its Cargo.toml. Every file directly in
 * src/bin/, tests/, benches/ or examples/ is a crate root of its own, and so
 * is the main.rs of a directory there. A file beside Cargo.toml (build.rs) is
 * one too. */
static bool rust_module_root(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                             const char *crate_dir, char *out, size_t outsz, bool *is_root) {
    static const char bin_dir[] = "bin/";
    const size_t dl = strlen(crate_dir);
    const char *rel = source_rel + (dl ? dl + SKIP_ONE : 0);
    const char *slash = strchr(rel, '/');
    const bool in_src = slash && strncmp(rel, "src/", (size_t)(slash - rel) + SKIP_ONE) == 0;
    const bool in_target =
        slash && (strncmp(rel, "tests/", (size_t)(slash - rel) + SKIP_ONE) == 0 ||
                  strncmp(rel, "benches/", (size_t)(slash - rel) + SKIP_ONE) == 0 ||
                  strncmp(rel, "examples/", (size_t)(slash - rel) + SKIP_ONE) == 0);
    bool own_roots = in_target;
    if (!in_src && !in_target &&
        (rust_file_indexed(ctx, crate_dir, "lib.rs") ||
         rust_file_indexed(ctx, crate_dir, "main.rs"))) {
        *is_root = false; /* rust_file_module makes lib.rs and main.rs "" */
        return snprintf(out, outsz, "%s", crate_dir) < (int)outsz;
    }
    if (in_src && strncmp(slash + SKIP_ONE, bin_dir, sizeof(bin_dir) - SKIP_ONE) == 0) {
        slash += sizeof(bin_dir) - SKIP_ONE;
        own_roots = true;
    }
    size_t n = slash ? (size_t)(slash - source_rel) : dl;
    if (n >= outsz) {
        return false;
    }
    memcpy(out, source_rel, n);
    out[n] = '\0';
    *is_root = !slash;
    const char *next = own_roots ? strchr(slash + SKIP_ONE, '/') : NULL;
    if (own_roots && !next) {
        *is_root = true;
    } else if (next && (size_t)(next - source_rel) < outsz) {
        const size_t sub = (size_t)(next - source_rel);
        memcpy(out, source_rel, sub);
        out[sub] = '\0';
        if (!rust_file_indexed(ctx, out, "main.rs")) {
            out[n] = '\0'; /* a shared module directory (tests/common/mod.rs) */
        }
    }
    return true;
}

/* root/rel, or rel when root is the repository root (""). */
static bool rust_join(char *out, size_t outsz, const char *root, const char *rel) {
    int n = snprintf(out, outsz, "%s%s%s", root, root[0] && rel[0] ? "/" : "", rel);
    return n >= 0 && (size_t)n < outsz;
}

/* The module path of the Rust file at path inside root, '/'-joined:
 * root/a/b.rs and root/a/b/mod.rs are "a/b", root/lib.rs and root/main.rs
 * are "". False when path is no .rs file under root. */
static bool rust_file_module(const char *path, const char *root, char *out, size_t outsz) {
    size_t rl = strlen(root);
    if (!path || (rl && (strncmp(path, root, rl) != 0 || path[rl] != '/'))) {
        return false;
    }
    const char *rel = path + (rl ? rl + SKIP_ONE : 0);
    size_t n = strlen(rel);
    if (n <= RUST_RS_EXT_LEN || strcmp(rel + n - RUST_RS_EXT_LEN, ".rs") != 0 ||
        n - RUST_RS_EXT_LEN >= outsz) {
        return false;
    }
    n -= RUST_RS_EXT_LEN;
    memcpy(out, rel, n);
    out[n] = '\0';
    if (strcmp(out, "lib") == 0 || strcmp(out, "main") == 0 || strcmp(out, "mod") == 0) {
        out[0] = '\0';
    } else if (n > RUST_MOD_TAIL_LEN && strcmp(out + n - RUST_MOD_TAIL_LEN, "/mod") == 0) {
        out[n - RUST_MOD_TAIL_LEN] = '\0';
    }
    return true;
}

/* The library root module of the package whose crate name is `name`, or NULL
 * when no Cargo.toml of the tree declares one that is in the graph. */
static const cbm_gbuf_node_t *rust_member_lib(const cbm_pipeline_ctx_t *ctx, const char *name) {
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    char key[PKGMAP_PATH_BUF];
    int n = snprintf(key, sizeof(key), "%s%s", PKGMAP_RUST_CRATE_KEY, name);
    if (!pkgmap || n <= 0 || (size_t)n >= sizeof(key)) {
        return NULL;
    }
    const char *qn = (const char *)cbm_ht_get(pkgmap, key);
    const cbm_gbuf_node_t *lib = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    return lib && lib->file_path && ends_with(lib->file_path, ".rs") ? lib : NULL;
}

extern "C" bool cbm_pipeline_rust_crate_in_tree(const char *name) {
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    char key[PKGMAP_PATH_BUF];
    int n = snprintf(key, sizeof(key), "%s%s", PKGMAP_RUST_CRATE_KEY, name);
    return pkgmap && n > 0 && (size_t)n < sizeof(key) && cbm_ht_get(pkgmap, key);
}

/* `core::start()` in a file with `mod core;`, or with an import named core, is a
 * project call. The child module stands beside a crate root and a mod.rs, else in
 * the directory of the file's name; both places are looked at. */
extern "C" bool cbm_pipeline_rust_local_head(const cbm_gbuf_t *gbuf, const char *project_name,
                                             const char *source_rel, const char *callee_name,
                                             const char *const *imp_keys, int imp_count) {
    const char *sep = callee_name ? strstr(callee_name, "::") : NULL;
    if (!sep || sep == callee_name || !source_rel || !ends_with(source_rel, ".rs")) {
        return false;
    }
    const std::string head(callee_name, (size_t)(sep - callee_name));
    for (int i = 0; i < imp_count; i++) {
        if (imp_keys[i] && head == imp_keys[i]) {
            return true;
        }
    }
    const std::string rel = source_rel;
    const size_t slash = rel.rfind('/');
    const std::string dir = slash == std::string::npos ? "" : rel.substr(0, slash + SKIP_ONE);
    const std::string own = rel.substr(0, rel.size() - RUST_RS_EXT_LEN) + "/";
    for (const std::string &base : {dir, own}) {
        for (const char *tail : {".rs", "/mod.rs"}) {
            char *qn =
                cbm_pipeline_fqn_compute(project_name, (base + head + tail).c_str(), "__file__");
            const bool found = qn && cbm_gbuf_find_by_qn(gbuf, qn);
            free(qn);
            if (found) {
                return true;
            }
        }
    }
    return false;
}

/* The module root (the directory of the library root) of that package. */
static bool rust_member_root(const cbm_pipeline_ctx_t *ctx, const char *name, char *out,
                             size_t outsz) {
    const cbm_gbuf_node_t *lib = rust_member_lib(ctx, name);
    if (!lib) {
        return false;
    }
    const char *slash = strrchr(lib->file_path, '/');
    const size_t n = slash ? (size_t)(slash - lib->file_path) : 0;
    if (n >= outsz) {
        return false;
    }
    memcpy(out, lib->file_path, n);
    out[n] = '\0';
    return true;
}

/* Whether `name` is a child module of the module at root/own: a file
 * root/own/name.rs or root/own/name/mod.rs is indexed. */
static bool rust_child_module(const cbm_pipeline_ctx_t *ctx, const char *root, const char *own,
                              const char *name) {
    char dir[PKGMAP_PATH_BUF];
    char file[PKGMAP_PATH_BUF];
    if (!rust_join(dir, sizeof(dir), root, own)) {
        return false;
    }
    for (const char *tail : {".rs", "/mod.rs"}) {
        int n = snprintf(file, sizeof(file), "%s%s", name, tail);
        if (n > 0 && (size_t)n < sizeof(file) && rust_file_indexed(ctx, dir, file)) {
            return true;
        }
    }
    return false;
}

/* Append the segments seg[from..n) to u->path and record each one with the
 * module path above it. False when nothing is named. */
static bool rust_use_finish(rust_use_t *u, int from) {
    if (!u->p.glob && from >= u->p.n) {
        return false; /* `use super;`, `use crate::{self}`: no item */
    }
    size_t len = strlen(u->path);
    u->from = from;
    u->base_len = len;
    int nseg = len ? SKIP_ONE : 0;
    for (size_t i = 0; i < len; i++) {
        nseg += u->path[i] == '/';
    }
    rust_cand_t seen[RUST_USE_MAX_SEGS];
    int nseen = 0;
    for (int i = from; i < u->p.n; i++) {
        seen[nseen++] = (rust_cand_t){u->p.seg[i], len, nseg++};
        int n = snprintf(u->path + len, sizeof(u->path) - len, "%s%s", len ? "/" : "", u->p.seg[i]);
        if (n < 0 || (size_t)n >= sizeof(u->path) - len) {
            return false;
        }
        len += (size_t)n;
    }
    u->has_leaf = !u->p.glob;
    u->ncands = 0;
    for (int i = nseen - SKIP_ONE; i >= 0 && u->ncands < RUST_USE_CANDS; i--) {
        u->cands[u->ncands++] = seen[i];
    }
    return true;
}

/* Classify one Rust import of source_rel and, for SCOPED, fill *u. */
static rust_use_kind_t rust_use_scope(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                      const char *module_path, rust_use_t *u) {
    char crate_dir[PKGMAP_PATH_BUF];
    char own[PKGMAP_PATH_BUF] = "";
    bool is_root = false;
    if (!source_rel || !rust_path_split(module_path, &u->p) ||
        !rust_crate_dir(ctx, source_rel, crate_dir, sizeof(crate_dir)) ||
        !rust_module_root(ctx, source_rel, crate_dir, u->root, sizeof(u->root), &is_root) ||
        (!is_root && !rust_file_module(source_rel, u->root, own, sizeof(own)))) {
        return RUST_USE_UNSCOPED;
    }
    u->path[0] = '\0';
    u->ncands = 0;
    const char *head = u->p.seg[0];
    int from = SKIP_ONE;
    if (!u->p.global && strcmp(head, "crate") == 0) {
        /* the crate root: path starts empty */
    } else if (!u->p.global && strcmp(head, "self") == 0) {
        snprintf(u->path, sizeof(u->path), "%s", own);
    } else if (!u->p.global && strcmp(head, "super") == 0) {
        snprintf(u->path, sizeof(u->path), "%s", own);
        for (from = 0; from < u->p.n && strcmp(u->p.seg[from], "super") == 0; from++) {
            if (!u->path[0]) {
                return RUST_USE_NO_TARGET; /* above the crate root */
            }
            char *up = strrchr(u->path, '/');
            *(up ? up : u->path) = '\0';
        }
    } else if (!u->p.global && rust_child_module(ctx, u->root, own, head)) {
        snprintf(u->path, sizeof(u->path), "%s", own);
        from = 0;
    } else if (!rust_member_root(ctx, head, u->root, sizeof(u->root))) {
        return RUST_USE_NO_TARGET; /* std, core, a dependency */
    } else if (from >= u->p.n) {
        return RUST_USE_CRATE;
    } else {
        is_root = false; /* another crate's root */
    }
    u->source_is_root = is_root;
    return rust_use_finish(u, from) ? RUST_USE_SCOPED : RUST_USE_NO_TARGET;
}

/* How well a definition in the module cand_mod fits the module path
 * want[0..want_len): leading segments in common, and segments it adds. */
static void rust_module_fit(const char *cand_mod, const char *want, size_t want_len, int *common,
                            int *extra) {
    *common = 0;
    *extra = 0;
    const char *a = cand_mod;
    size_t bi = 0;
    bool diverged = false;
    while (*a) {
        size_t al = strcspn(a, "/");
        size_t bl = 0;
        while (bi + bl < want_len && want[bi + bl] != '/') {
            bl++;
        }
        if (!diverged && bi < want_len && al == bl && strncmp(a, want + bi, al) == 0) {
            (*common)++;
            bi += bl + (bi + bl < want_len ? SKIP_ONE : 0);
        } else {
            diverged = true;
            (*extra)++;
        }
        a += al + (a[al] ? SKIP_ONE : 0);
    }
}

typedef struct {
    const cbm_gbuf_node_t *node;
    int extra; /* module segments below the named module */
    bool tied; /* another definition of the name fits with the same extra */
} rust_pick_t;

/* What a segment of a use path can name. */
typedef enum {
    RUST_PICK_ITEM = 0, /* the last segment: a function, a type or a module */
    RUST_PICK_TYPE,     /* a segment before it: a module or a type, never a function */
    RUST_PICK_VALUE,    /* the last segment again: a const or a static */
} rust_pick_kind_t;

/* A `use` names an item of a module; a method is reached through its type and
 * is never a candidate. Without this a method of the name in the module's own
 * file beat the function: `Project::process` sorts before `process`, and a
 * `Budget::unconstrained` in `mod.rs` sits one level above the submodule's
 * `fn unconstrained`. */
static bool rust_pick_label(const char *label, rust_pick_kind_t kind) {
    switch (kind) {
    case RUST_PICK_TYPE:
        return cbm_label_is_type_like(label);
    case RUST_PICK_VALUE:
        return strcmp(label, "Variable") == 0;
    case RUST_PICK_ITEM:
        break;
    }
    return import_targetable_label(label) && strcmp(label, "Method") != 0;
}

/* The definition named c->name inside the module subtree the path names above
 * it (the module itself or a submodule that re-exports through it): fewest
 * extra segments, then smallest QN; `tied` reports a second definition at the
 * same depth. */
static rust_pick_t rust_use_pick(const cbm_pipeline_ctx_t *ctx, const char *source_file_qn,
                                 const rust_use_t *u, const rust_cand_t *c, rust_pick_kind_t kind) {
    rust_pick_t best = {NULL, 0, false};
    const cbm_gbuf_node_t **hits = NULL;
    int n = 0;
    if (cbm_gbuf_find_by_name(ctx->gbuf, c->name, &hits, &n) != 0 || !hits) {
        return best;
    }
    for (int i = 0; i < n; i++) {
        const cbm_gbuf_node_t *cand = hits[i];
        char cand_mod[PKGMAP_PATH_BUF];
        if (!cand || !cand->qualified_name || !cand->label || !rust_pick_label(cand->label, kind) ||
            cbm_node_props_generated(cand->properties_json) ||
            (source_file_qn && strcmp(cand->qualified_name, source_file_qn) == 0) ||
            !rust_file_module(cand->file_path, u->root, cand_mod, sizeof(cand_mod))) {
            continue;
        }
        int common = 0;
        int extra = 0;
        rust_module_fit(cand_mod, u->path, c->mod_len, &common, &extra);
        if (common != c->nmod) {
            continue;
        }
        if (!best.node || extra < best.extra) {
            best = (rust_pick_t){cand, extra, false};
        } else if (extra == best.extra) {
            best.tied = true;
            if (strcmp(cand->qualified_name, best.node->qualified_name) < 0) {
                best.node = cand;
            }
        }
    }
    return best;
}

/* Resolve a SCOPED Rust import inside u->root, never outside it: the item at
 * its module, else the module the full path names (`use crate::a::b;`, a
 * glob), else the item re-exported from a submodule of its module, else the
 * type an associated item or enum variant belongs to. Nothing else: an item
 * the crate re-exports from another crate is no item of this crate.
 *
 * A submodule item is taken only when it is the one definition of the name at
 * its depth. Which of two the module re-exports is written in its `pub use`
 * lines, which this does not read: `sync::Semaphore` can be
 * `sync/semaphore.rs`'s while the smallest QN names a private type of that
 * name in `sync/batch_semaphore.rs`. Two candidates are no target. */
static const cbm_gbuf_node_t *rust_use_resolve(const cbm_pipeline_ctx_t *ctx,
                                               const char *source_rel, const char *source_file_qn,
                                               const rust_use_t *u) {
    rust_pick_t leaf = {NULL, 0, false};
    if (u->has_leaf) {
        leaf = rust_use_pick(ctx, source_file_qn, u, &u->cands[0], RUST_PICK_ITEM);
        if (leaf.node && leaf.extra == 0) {
            return leaf.node;
        }
        if (leaf.tied) {
            leaf.node = NULL;
        }
    }
    char work[PKGMAP_PATH_BUF];
    if (u->path[0] && rust_join(work, sizeof(work), u->root, u->path)) {
        const cbm_gbuf_node_t *mod = resolve_module_prefixes(ctx, source_rel, source_file_qn, work,
                                                             strlen(work), true, false);
        if (mod) {
            return mod;
        }
    }
    if (!u->path[0] && u->p.glob) { /* `use crate::*`, `use super::*` */
        for (const char *file : {"lib", "main"}) {
            char *qn = rust_join(work, sizeof(work), u->root, file)
                           ? cbm_pipeline_fqn_module(ctx->project_name, work)
                           : NULL;
            const cbm_gbuf_node_t *root = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
            free(qn);
            if (root) {
                return root;
            }
        }
    }
    if (leaf.node) {
        return leaf.node;
    }
    if (u->has_leaf) {
        rust_pick_t value = rust_use_pick(ctx, source_file_qn, u, &u->cands[0], RUST_PICK_VALUE);
        if (value.node && (value.extra == 0 || !value.tied)) {
            return value.node;
        }
    }
    for (int i = u->has_leaf ? SKIP_ONE : 0; i < u->ncands; i++) {
        rust_pick_t owner = rust_use_pick(ctx, source_file_qn, u, &u->cands[i], RUST_PICK_TYPE);
        if (owner.node && (owner.extra == 0 || !owner.tied)) {
            return owner.node;
        }
    }
    return NULL;
}

/* ── Rust re-exports (fork-side) ───────────────────────────────────── */

/* `pub use mise_util::cmd;` gives cmd's items a second path, and a child module
 * reads what its parent imports (`use super::Settings;`). Neither path names a
 * definition, so rust_use_resolve finds nothing there. What a module imports is
 * its file's IMPORTS edges: the walk below takes the path one segment at a time
 * and follows them. (Upstream reads the `use` records its doc-link index keeps,
 * 37cab91b0; this fork has no such index.) */
enum { RUST_WALK_MAX = 32, RUST_REEXPORT_ROUNDS = 8 };

typedef struct {
    std::string file;
    int left; /* segments still to resolve there */
} rust_walk_step_t;

typedef struct {
    const cbm_pipeline_ctx_t *ctx;
    std::string root_file; /* the crate's root file when it is not lib.rs or main.rs */
    std::vector<rust_walk_step_t> steps; /* visited: a cycle ends there */
} rust_walk_t;

/* The definition `name` of the file, inline modules included (a QN does not
 * carry them). */
static const cbm_gbuf_node_t *rust_file_item(const cbm_pipeline_ctx_t *ctx, const char *file,
                                             const char *name, rust_pick_kind_t kind) {
    const cbm_gbuf_node_t **hits = NULL;
    int n = 0;
    const cbm_gbuf_node_t *best = NULL;
    if (cbm_gbuf_find_by_name(ctx->gbuf, name, &hits, &n) != 0) {
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        const cbm_gbuf_node_t *cand = hits[i];
        if (cand->file_path && strcmp(cand->file_path, file) == 0 && cand->label &&
            !node_is_module_like(cand) && rust_pick_label(cand->label, kind) &&
            (!best || strcmp(cand->qualified_name, best->qualified_name) < 0)) {
            best = cand;
        }
    }
    return best;
}

static const cbm_gbuf_node_t *rust_file_module_node(const cbm_pipeline_ctx_t *ctx,
                                                    const char *file) {
    char *qn = cbm_pipeline_fqn_module(ctx->project_name, file);
    const cbm_gbuf_node_t *node = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    free(qn);
    return node;
}

/* The file of the child module `name` of the module `file`, or "": beside a
 * crate root and a mod.rs, else in the directory of the file's name. */
static std::string rust_child_file(const rust_walk_t *walk, const std::string &file,
                                   const char *name) {
    const size_t slash = file.rfind('/');
    const size_t base = slash == std::string::npos ? 0 : slash + SKIP_ONE;
    const std::string stem = file.substr(base, file.size() - base - RUST_RS_EXT_LEN);
    std::string dir = file.substr(0, slash == std::string::npos ? 0 : slash);
    if (stem != "mod" && stem != "lib" && stem != "main" && file != walk->root_file) {
        dir = dir.empty() ? stem : dir + "/" + stem;
    }
    for (const char *tail : {".rs", "/mod.rs"}) {
        const std::string rel = std::string(name) + tail;
        if (rust_file_indexed(walk->ctx, dir.c_str(), rel.c_str())) {
            return dir.empty() ? rel : dir + "/" + rel;
        }
    }
    return {};
}

static const cbm_gbuf_node_t *rust_walk(rust_walk_t *walk, const std::string &file,
                                        const char *const *seg, int n, bool glob);

/* What the module `file` imports under the name seg[0], followed by the rest
 * of the path. A name bound by several globs with different answers has none. */
static const cbm_gbuf_node_t *rust_walk_imports(rust_walk_t *walk, const std::string &file,
                                                const char *const *seg, int n, bool glob) {
    const cbm_gbuf_t *gbuf = walk->ctx->gbuf;
    char *qn = cbm_pipeline_fqn_compute(walk->ctx->project_name, file.c_str(), "__file__");
    const cbm_gbuf_node_t *node = qn ? cbm_gbuf_find_by_qn(gbuf, qn) : NULL;
    free(qn);
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (!node ||
        cbm_gbuf_find_edges_by_source_type(gbuf, node->id, "IMPORTS", &edges, &count) != 0) {
        return NULL;
    }
    const bool last = n == SKIP_ONE && !glob;
    const cbm_gbuf_node_t *found = NULL;
    for (const bool star : {false, true}) {
        for (int i = 0; i < count; i++) {
            const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(gbuf, edges[i]->target_id);
            if (!target || !target->file_path || !ends_with(target->file_path, ".rs") ||
                import_edge_name(edges[i]) != (star ? "*" : seg[0])) {
                continue;
            }
            const cbm_gbuf_node_t *hit = NULL;
            if (star) {
                hit = node_is_module_like(target) ? rust_walk(walk, target->file_path, seg, n, glob)
                                                  : NULL;
            } else if (last) {
                hit = target;
            } else if (node_is_module_like(target)) {
                hit = rust_walk(walk, target->file_path, seg + SKIP_ONE, n - SKIP_ONE, glob);
            } else if (cbm_label_is_type_like(target->label)) {
                hit = target;
            }
            if (found && hit && hit != found) {
                return NULL;
            }
            found = hit ? hit : found;
        }
        if (found) {
            return found;
        }
    }
    return NULL;
}

/* The node the path seg[0..n) names when it is read in the module `file`. An
 * associated item or an enum variant is its type; a glob names the module. */
static const cbm_gbuf_node_t *rust_walk(rust_walk_t *walk, const std::string &file,
                                        const char *const *seg, int n, bool glob) {
    const cbm_pipeline_ctx_t *ctx = walk->ctx;
    if (n == 0) {
        return glob ? rust_file_module_node(ctx, file.c_str()) : NULL;
    }
    if (walk->steps.size() >= RUST_WALK_MAX ||
        std::any_of(walk->steps.begin(), walk->steps.end(),
                    [&](const rust_walk_step_t &s) { return s.left == n && s.file == file; })) {
        return NULL;
    }
    walk->steps.push_back({file, n});

    const bool last = n == SKIP_ONE && !glob;
    const cbm_gbuf_node_t *item =
        rust_file_item(ctx, file.c_str(), seg[0], last ? RUST_PICK_ITEM : RUST_PICK_TYPE);
    if (last && item) {
        return item;
    }
    const std::string child = rust_child_file(walk, file, seg[0]);
    if (!child.empty()) {
        return last ? rust_file_module_node(ctx, child.c_str())
                    : rust_walk(walk, child, seg + SKIP_ONE, n - SKIP_ONE, glob);
    }
    if (!item && last) {
        item = rust_file_item(ctx, file.c_str(), seg[0], RUST_PICK_VALUE);
    }
    if (!item) {
        item = rust_walk_imports(walk, file, seg, n, glob);
    }
    if (!item && !last && !glob) { /* `mod sealed { pub struct Conn; }` in this file */
        item = rust_file_item(ctx, file.c_str(), seg[n - SKIP_ONE], RUST_PICK_ITEM);
    }
    return item;
}

/* The type a scoped path ends in, when neither its module nor what that module
 * imports shows it: a `mod` or `pub use` wrapped in a macro (tokio's
 * `cfg_net! { pub mod unix; }`) leaves nothing to follow. The compiler accepted
 * the path, so the type is taken when the crate has exactly one of the name and
 * it lies below the path's first module: `io::unix::AsyncFd` is
 * `io/async_fd.rs`'s, while `io::Error` is not `time/error.rs`'s but std's.
 * Functions, macros and modules are not taken: their names repeat what the crate
 * re-exports from others (`tokio::join!` and `io::join`). */
static const cbm_gbuf_node_t *rust_crate_type(const cbm_pipeline_ctx_t *ctx, const rust_use_t *u) {
    const char *name = u->has_leaf ? u->cands[0].name : "";
    if (name[0] < 'A' || name[0] > 'Z') {
        return NULL;
    }
    const cbm_gbuf_node_t **hits = NULL;
    int n = 0;
    const cbm_gbuf_node_t *only = NULL;
    int common = 0;
    if (cbm_gbuf_find_by_name(ctx->gbuf, name, &hits, &n) != 0) {
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        char mod[PKGMAP_PATH_BUF];
        if (hits[i]->label && rust_pick_label(hits[i]->label, RUST_PICK_TYPE) &&
            rust_file_module(hits[i]->file_path, u->root, mod, sizeof(mod))) {
            if (only) {
                return NULL;
            }
            only = hits[i];
            int extra = 0;
            rust_module_fit(mod, u->path, u->cands[0].mod_len, &common, &extra);
        }
    }
    return common > 0 ? only : NULL;
}

/* The target of an import rust_use_resolve has none for. `imports_only`: just
 * what the re-exports show, without the crate's only type of the name. */
static const cbm_gbuf_node_t *rust_reexport(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                            const CBMImport *imp, bool imports_only) {
    rust_use_t u;
    if (!source_rel || !imp || !imp->module_path || !ends_with(source_rel, ".rs") ||
        rust_use_scope(ctx, source_rel, imp->module_path, &u) != RUST_USE_SCOPED) {
        return NULL;
    }
    const std::string module(u.path, u.base_len);
    std::vector<std::string> starts;
    if (!module.empty()) {
        starts = {module + ".rs", module + "/mod.rs"};
    } else if (u.source_is_root) {
        starts = {strrchr(source_rel, '/') ? strrchr(source_rel, '/') + SKIP_ONE : source_rel};
    } else {
        starts = {"lib.rs", "main.rs"};
    }
    for (const std::string &start : starts) {
        if (!rust_file_indexed(ctx, u.root, start.c_str())) {
            continue;
        }
        const std::string file = u.root[0] ? std::string(u.root) + "/" + start : start;
        rust_walk_t walk = {ctx, u.source_is_root ? file : "", {}};
        const cbm_gbuf_node_t *hit =
            rust_walk(&walk, file, u.p.seg + u.from, u.p.n - u.from, u.p.glob);
        if (hit) {
            return hit;
        }
    }
    return imports_only ? NULL : rust_crate_type(ctx, &u);
}

const cbm_gbuf_node_t *cbm_pipeline_rust_reexport(const cbm_pipeline_ctx_t *ctx,
                                                  const char *source_rel, const CBMImport *imp) {
    return rust_reexport(ctx, source_rel, imp, false);
}

int cbm_pipeline_link_rust_reexports(const cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                     int file_count, CBMFileResult *const *results) {
    struct Pending {
        int file;
        const CBMImport *imp;
        const cbm_gbuf_node_t *source;
        const cbm_gbuf_node_t *target;
    };
    std::vector<Pending> pending;
    for (int i = 0; i < file_count; i++) {
        if (files[i].language != CBM_LANG_RUST || !results[i] || results[i]->imports.count == 0) {
            continue;
        }
        char *qn = cbm_pipeline_fqn_compute(ctx->project_name, files[i].rel_path, "__file__");
        const cbm_gbuf_node_t *source = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
        for (int j = 0; source && j < results[i]->imports.count; j++) {
            const CBMImport *imp = &results[i]->imports.items[j];
            rust_use_t u;
            if (imp->module_path &&
                rust_use_scope(ctx, files[i].rel_path, imp->module_path, &u) == RUST_USE_SCOPED &&
                !rust_use_resolve(ctx, files[i].rel_path, qn, &u)) {
                pending.push_back({i, imp, source, NULL});
            }
        }
        free(qn);
    }
    /* A re-export can name a re-export. Each round reads the edges as the round
     * before left them, so the answer does not depend on the file order. */
    int linked = 0;
    bool imports_only = true;
    for (int round = 0; round < RUST_REEXPORT_ROUNDS && !pending.empty(); round++) {
        for (Pending &p : pending) {
            p.target = rust_reexport(ctx, files[p.file].rel_path, p.imp, imports_only);
        }
        const size_t before = pending.size();
        for (const Pending &p : pending) {
            if (!p.target || p.target == p.source) {
                continue;
            }
            char name[CBM_SZ_128];
            char props[CBM_SZ_256];
            cbm_json_escape(name, sizeof(name), p.imp->local_name ? p.imp->local_name : "");
            int n = snprintf(props, sizeof(props), "{\"local_name\":\"%s\"}", name);
            cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, files[p.file].rel_path);
            cbm_gbuf_insert_edge(ctx->gbuf, p.source->id, p.target->id, "IMPORTS",
                                 cbm_json_props_checked(props, n, sizeof(props)));
            cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, NULL);
            linked++;
        }
        std::erase_if(pending, [](const Pending &p) { return p.target != NULL; });
        if (pending.size() == before) {
            if (!imports_only) {
                break;
            }
            imports_only = false;
        }
    }
    return linked;
}

/* Language-generic strategies retain their ordering. A PHP `use` that has no
 * declared-namespace answer (a global `use Closure;`, or a run without a
 * complete namespace map) restricts candidates to PHP files BEFORE any winner
 * is selected, so a non-PHP collision cannot hide a later PHP hit (#1186). */
/* ── Java and Kotlin imports ──────────────────────────────────────── */

/* The files that declare each top-level name of each package ("pkg.Name"). A
 * name can have several: a Kotlin `expect` and its `actual`s, two modules of a
 * build. */
struct cbm_declared_names {
    std::unordered_map<std::string, std::vector<const cbm_gbuf_node_t *>> files;
};

bool cbm_import_names_declaration(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_KOTLIN;
}

/* Leading directories two paths share. */
static int import_shared_dirs(const char *a, const char *b) {
    int shared = 0;
    for (; a && b && *a && *a == *b; a++, b++) {
        shared += *a == '/';
    }
    return shared;
}

/* The file that declares `key` ("pkg.Name"): of several the one nearest the
 * importer (most leading directories shared), then the first by path. */
static const cbm_gbuf_node_t *declaring_file(const cbm_declared_names_t *names,
                                             const char *source_rel, const char *key) {
    if (!names) {
        return NULL;
    }
    auto it = names->files.find(key);
    if (it == names->files.end()) {
        return NULL;
    }
    const cbm_gbuf_node_t *best = NULL;
    int best_shared = 0;
    for (const cbm_gbuf_node_t *file : it->second) {
        int shared = import_shared_dirs(source_rel, file->file_path);
        if (!best || shared > best_shared ||
            (shared == best_shared && strcmp(file->file_path, best->file_path) < 0)) {
            best = file;
            best_shared = shared;
        }
    }
    return best;
}

/* The first file of a namespace-map value (a '\n'-delimited list of __file__
 * QNs) that is not the importing one: what an import of the whole package
 * stands for. */
static const cbm_gbuf_node_t *first_namespace_file(const cbm_gbuf_t *gbuf, const char *list,
                                                   const char *source_file_qn, bool php_only) {
    for (const char *seg = list; seg && *seg;) {
        const char *eol = strchr(seg, '\n');
        size_t len = eol ? (size_t)(eol - seg) : strlen(seg);
        char qbuf[CBM_SZ_1K];
        if (len > 0 && len < sizeof(qbuf)) {
            memcpy(qbuf, seg, len);
            qbuf[len] = '\0';
            const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gbuf, qbuf);
            if (n && (!php_only || node_in_php_file(n)) &&
                (!source_file_qn || strcmp(n->qualified_name, source_file_qn) != 0)) {
                return n;
            }
        }
        seg = eol ? eol + 1 : NULL;
    }
    return NULL;
}

/* A Java or Kotlin import names a declaration by its package, not by a path:
 * the target is the file that declares it, whatever the file is called (upstream
 * 4c936fc33). A nested type or a member (`pkg.Type.member`) stands in the file
 * of its type. A name its package does not declare (generated by a build) and a
 * package no file of the project declares (a library's) have no target: the
 * project's same-named definitions are others. An on-demand import takes the
 * package's first file; Java's is recorded as the bare package (`pkg` of
 * `import pkg.*`), which no other import can name. */
static const cbm_gbuf_node_t *resolve_declared_import(const cbm_pipeline_ctx_t *ctx,
                                                      const char *source_rel,
                                                      const char *source_file_qn,
                                                      const CBMImport *imp,
                                                      const CBMHashTable *namespace_map) {
    char path[PKGMAP_PATH_BUF];
    const char *alias = strstr(imp->module_path, " as "); /* Kotlin's `pkg.Name as Other` */
    size_t len = alias ? (size_t)(alias - imp->module_path) : strlen(imp->module_path);
    if (len >= sizeof(path)) {
        return NULL;
    }
    memcpy(path, imp->module_path, len);
    path[len] = '\0';
    if (len > PAIR_LEN && strcmp(path + len - PAIR_LEN, ".*") == 0) {
        path[len - PAIR_LEN] = '\0';
    }
    const char *files = (const char *)cbm_ht_get(namespace_map, path);
    if (files && !declaring_file(ctx->declared_names, source_rel, path)) {
        return first_namespace_file(ctx->gbuf, files, source_file_qn, false);
    }
    /* The longest package the project declares, then the name inside it. */
    for (bool first = true; first || !cbm_ht_has(namespace_map, path); first = false) {
        const cbm_gbuf_node_t *file = declaring_file(ctx->declared_names, source_rel, path);
        if (file) {
            bool self = source_file_qn && strcmp(file->qualified_name, source_file_qn) == 0;
            return self ? NULL : file;
        }
        char *dot = strrchr(path, '.');
        if (!dot) {
            break;
        }
        *dot = '\0';
    }
    return NULL;
}

static const cbm_gbuf_node_t *resolve_import_strategies(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, CBMHashTable *namespace_map, bool php_only) {
    const CBMLanguage src_lang = cbm_language_for_filename(path_leaf(source_rel ? source_rel : ""));

    /* Java and Kotlin: the file that declares the name comes before the path,
     * which ends at the Folder of the package where the packages start at the
     * root of the tree. */
    const bool declared = namespace_map && !php_only && cbm_import_names_declaration(src_lang);
    if (declared) {
        const cbm_gbuf_node_t *file =
            resolve_declared_import(ctx, source_rel, source_file_qn, imp, namespace_map);
        if (file) {
            return file;
        }
    }

    /* Rust: a `use` path names an item of one crate, never a same-named
     * definition of another crate (see rust_use_scope). Before Strategy 1,
     * which reads the path's head as any manifest's package name. */
    if (src_lang == CBM_LANG_RUST && !php_only) {
        rust_use_t ru;
        switch (rust_use_scope(ctx, source_rel, imp->module_path, &ru)) {
        case RUST_USE_NO_TARGET:
            return NULL;
        case RUST_USE_CRATE:
            return rust_member_lib(ctx, ru.p.seg[0]);
        case RUST_USE_SCOPED:
            return rust_use_resolve(ctx, source_rel, source_file_qn, &ru);
        case RUST_USE_UNSCOPED:
            break;
        }
    }

    /* Strategy 1: module-path resolution → existing node (Python/TS/Go).
     * No label filter here: directory-module languages (Go/Java packages)
     * legitimately resolve straight to a Folder node -- that's the intended,
     * correct import target, not a collision. The Folder-collision problem
     * (#767) only shows up downstream, in Strategy 4's retry-with-truncated-
     * path loop, which re-enters resolve_module with a DIFFERENT, shortened
     * string that the original import never named. */
    char *target_qn = cbm_pipeline_resolve_module(ctx, source_rel, imp->module_path);
    const cbm_gbuf_node_t *target = target_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, target_qn) : NULL;
    free(target_qn);
    if (target && (!php_only || node_in_php_file(target))) {
        return prefer_import_member(ctx, source_rel, imp, target, php_only);
    }

    /* ECMAScript: a specifier that names one file of the tree, or a module
     * outside it, has one right target, which Strategy 1 has just missed. The
     * name-guess fallbacks below would bind it to an unrelated definition
     * (`./App.vue` absent -> a test's App, `ws` -> the ws.ts beside the
     * importer, `node:assert/strict` -> a spec's assert), so such an import
     * stays unbound, as a Go import does (#1934; upstream 18629353). */
    if (!php_only && es_module_importer(src_lang)) {
        char path[PKGMAP_PATH_BUF];
        switch (es_specifier_kind(ctx, source_rel, imp->module_path, path, sizeof(path))) {
        case ES_SPECIFIER_EXTERNAL:
            return NULL;
        case ES_SPECIFIER_TREE_PATH:
            return resolve_es_tree_file(ctx, source_rel, source_file_qn, imp, path);
        case ES_SPECIFIER_OTHER:
            break;
        }
    }

    if (declared) {
        return NULL;
    }

    /* Name-guess fallbacks below (Strategy 1b sibling-file, Strategy 3
     * symbol-name) are gated per importing-file language -- see
     * cbm_import_symbol_fallback_allowed (#1934). */
    const bool symbol_fallback_allowed = cbm_import_symbol_fallback_allowed(src_lang);

    /* Strategy 1b: sibling-file resolution for build/markup grammars whose
     * import string is a sibling filename or directory (SCSS partials, Just/
     * BitBake/func includes, Meson subdir, Pony use). Its label filter admits
     * symbols too, so for Go it re-creates the Strategy-3 bug one directory
     * closer (`os/exec` -> a same-package exec() method) -- gated the same. */
    if (symbol_fallback_allowed) {
        const cbm_gbuf_node_t *sib =
            resolve_sibling_file(ctx, source_rel, source_file_qn, imp->module_path, php_only);
        if (sib) {
            return sib;
        }
    }

    /* Strategy 1c: relative non-module files can have a File QN that does not
     * match the module QN above. Resolve the exact file after module and
     * sibling lookup. */
    const cbm_gbuf_node_t *rel_file =
        resolve_relative_file(ctx, source_rel, source_file_qn, imp->module_path, php_only);
    if (rel_file) {
        return rel_file;
    }

    /* Strategy 2: namespace map.  `using App.Utils`, `import com.example.Foo`,
     * `use App\Utils\Helper` name a NAMESPACE (or a member of it) that the
     * path-based QN cannot express.  Try the full module path and progressively
     * shorter prefixes (dropping the trailing member segment) so both a bare
     * namespace import and a member import resolve to the declaring file. */
    if (namespace_map) {
        /* Normalize separators to '.' for namespace keys (PHP uses '\\').
         * Strip decorations first so `com.example.Util as U`, `crate::ops::*`
         * and `App\Utils\{A, B}` reduce to a clean dotted path. */
        char norm[1024];
        snprintf(norm, sizeof(norm), "%s", imp->module_path);
        char *brace = strchr(norm, '{');
        if (brace) {
            *brace = '\0'; /* drop the group; the prefix is the namespace */
        }
        char *as = strstr(norm, " as ");
        if (as) {
            *as = '\0';
        }
        for (char *p = norm; *p; p++) {
            if (*p == '\\' || *p == ':' || *p == '/') {
                *p = '.';
            }
        }
        /* Strip trailing glob/separator noise. */
        size_t nl = strlen(norm);
        while (nl > 0 && (norm[nl - 1] == '*' || norm[nl - 1] == '.' || norm[nl - 1] == ' ')) {
            norm[--nl] = '\0';
        }
        /* Collapse any "::"-induced empty segments ("a..b" → "a.b"). */
        for (;;) {
            char *dd = strstr(norm, "..");
            if (!dd) {
                break;
            }
            memmove(dd, dd + 1, strlen(dd + 1) + 1);
        }
        for (;;) {
            /* Not the importing file, so a same-package wildcard import
             * resolves to a sibling. */
            const cbm_gbuf_node_t *n = first_namespace_file(
                ctx->gbuf, (const char *)cbm_ht_get(namespace_map, norm), source_file_qn, php_only);
            if (n) {
                return n;
            }
            char *dot = strrchr(norm, '.');
            if (!dot) {
                break;
            }
            *dot = '\0';
        }
    }

    if (src_lang == CBM_LANG_PYTHON) {
        const cbm_gbuf_node_t *member = resolve_python_source_root(ctx, source_rel, imp);
        if (member && (!source_file_qn || strcmp(member->qualified_name, source_file_qn) != 0)) {
            return member;
        }
    }

    /* Strategy 3: symbol-name fallback.  Derive a representative imported
     * symbol (handling alias / glob / grouped forms) and match it against an
     * in-graph definition of the same simple name in another file
     * (Rust `helper`, Java `Util`, Kotlin grouped, ...).
     * Gated per importing-file language, like Strategy 1b above (#1934). */
    char symbuf[256];
    /* Prefer the clean candidate from the module path; the local_name may be an
     * alias (Rust `as h`, Kotlin `as U`) that names no real symbol. */
    const char *seg = import_candidate_symbol(imp->module_path, symbuf, sizeof(symbuf));
    if (!seg && imp->local_name && imp->local_name[0] && strcmp(imp->local_name, "*") != 0) {
        seg = imp->local_name;
    }
    /* Build the candidate symbol list: the derived symbol plus, when the import
     * is a dotted member path like `com.example.Config.DEFAULT`, the enclosing
     * type segments (`Config`).  This resolves object/class-member imports to
     * the declaring type when the leaf member isn't an importable node. */
    const char *cands[8];
    int ncands = 0;
    if (seg && seg[0] && strcmp(seg, "*") != 0) {
        cands[ncands++] = seg;
    }
    {
        /* Strip decorations, normalize separators to '.', and collect the
         * trailing path segments (last first) as fallback candidates. */
        char mp[1024];
        snprintf(mp, sizeof(mp), "%s", imp->module_path);
        char *br = strchr(mp, '{');
        if (br) {
            *br = '\0';
        }
        char *as3 = strstr(mp, " as ");
        if (as3) {
            *as3 = '\0';
        }
        for (char *p = mp; *p; p++) {
            if (*p == '\\' || *p == ':' || *p == '/') {
                *p = '.';
            }
        }
        /* Walk segments from the end. */
        char *end = mp + strlen(mp);
        while (end > mp && ncands < 8) {
            char *dot = NULL;
            for (char *p = end - 1; p >= mp; p--) {
                if (*p == '.') {
                    dot = p;
                    break;
                }
            }
            const char *s = dot ? dot + 1 : mp;
            if (s[0] && strcmp(s, "*") != 0) {
                bool dup = false;
                for (int k = 0; k < ncands; k++) {
                    if (strcmp(cands[k], s) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    cands[ncands++] = s;
                }
            }
            if (!dot) {
                break;
            }
            *dot = '\0';
            end = dot;
        }
        /* #2127: a Python import whose module is not in the project (stdlib /
         * third party) may only fall back to a hit that spells its chain. */
        const bool py_import = symbol_fallback_allowed && src_lang == CBM_LANG_PYTHON;
        const bool py_external =
            py_import && !python_import_module_in_project(ctx, source_rel, imp->module_path);
        for (int ci = 0; symbol_fallback_allowed && ci < ncands; ci++) {
            const cbm_gbuf_node_t **hits = NULL;
            int n = 0;
            if (cbm_gbuf_find_by_name(ctx->gbuf, cands[ci], &hits, &n) == 0 && hits) {
                /* Among equally-named candidates pick the lexicographically
                 * smallest QN, not the first hit: the by-name array follows
                 * worker merge order, and a first-hit pick let ambiguous
                 * names (two Makefiles both defining an `echo` target)
                 * resolve differently between identical runs — which then
                 * rippled into the importing file's reachability set and
                 * flipped its CALLS attributions too. */
                const cbm_gbuf_node_t *best = NULL;
                int best_rank = 0;
                for (int i = 0; i < n; i++) {
                    const cbm_gbuf_node_t *cand = hits[i];
                    if (!cand || (php_only && !node_in_php_file(cand)) ||
                        !import_targetable_label(cand->label)) {
                        continue;
                    }
                    if (source_file_qn && cand->qualified_name &&
                        strcmp(cand->qualified_name, source_file_qn) == 0) {
                        continue; /* self */
                    }
                    /* Nor a generated member (a Java record's implicit
                     * accessor, an instance method no import can name): a
                     * package segment that merely spells it
                     * (`javax.crypto.spec` -> spec()) must not bind the
                     * import, or every use of the imported name, to it
                     * (upstream 6c52e826). */
                    if (cbm_node_props_generated(cand->properties_json) ||
                        /* A Python def-local (#1548) is no importable name. */
                        import_candidate_is_python_local(ctx->gbuf, cand)) {
                        continue;
                    }
                    if (py_external && python_external_hit_rejected(imp, cands[ci], ci > 0, cand)) {
                        continue; /* #2127: not the external module's symbol */
                    }
                    int rank = py_import && !py_external
                                   ? python_internal_hit_rank(imp, cands[ci], ci > 0, cand)
                                   : 1;
                    if (rank == 0) {
                        continue;
                    }
                    if (!best || rank > best_rank ||
                        (rank == best_rank && cand->qualified_name && best->qualified_name &&
                         strcmp(cand->qualified_name, best->qualified_name) < 0)) {
                        best = cand;
                        best_rank = rank;
                    }
                }
                if (best) {
                    return best;
                }
            }
        }
    }

    /* Strategy 4: crate-relative module path → File/Module node.  Rust glob
     * `use crate::ops::*` names a module, not a symbol; strip the glob and the
     * `crate::`/`self::`/`super::` prefix, convert `::`→`/`, then resolve the
     * remaining path (and successive prefixes) to a Module/File node. */
    {
        char mp[1024];
        snprintf(mp, sizeof(mp), "%s", imp->module_path);
        char *brace = strchr(mp, '{');
        if (brace) {
            *brace = '\0';
        }
        char *as2 = strstr(mp, " as ");
        if (as2) {
            *as2 = '\0';
        }
        /* Convert "::" → "/" (drop the doubled colon cleanly). */
        char clean[1024] = ""; /* first byte defined even on the zero-write path */
        size_t ci = 0;
        for (const char *p = mp; *p && ci + 1 < sizeof(clean); p++) {
            if (*p == ':') {
                if (ci > 0 && clean[ci - 1] == '/') {
                    continue; /* collapse "::" → single "/" */
                }
                clean[ci++] = '/';
            } else if (*p == '*' || *p == ' ') {
                continue;
            } else {
                clean[ci++] = *p;
            }
        }
        clean[ci] = '\0';
        /* Drop trailing slashes. */
        while (ci > 0 && clean[ci - 1] == '/') {
            clean[--ci] = '\0';
        }
        /* Strip a leading crate-relative prefix. */
        const char *body = clean;
        static const char *prefixes[] = {"crate/", "self/", "super/", NULL};
        for (const char **pf = prefixes; *pf; pf++) {
            size_t pl = strlen(*pf);
            if (strncmp(body, *pf, pl) == 0) {
                body += pl;
                break;
            }
        }
        if (body[0]) {
            char work[1024];
            snprintf(work, sizeof(work), "%s", body);
            return resolve_module_prefixes(ctx, source_rel, source_file_qn, work, 0, false,
                                           php_only);
        }
    }

    return NULL;
}

/* ── PHP `use` of a namespaced name (#1186) ───────────────────────── */

/* The shape of a PHP `use` import. The importing file is PHP and the path is
 * a name: identifier segments, joined by '\' when qualified. require/include
 * paths ("lib/x.php", 'a\b.php') contain '/', '.' or quotes: PHP_USE_NONE. */
typedef enum {
    PHP_USE_NONE = 0,   /* not a PHP `use` (other language, require/include) */
    PHP_USE_GLOBAL,     /* `use Closure;` names the global namespace */
    PHP_USE_NAMESPACED, /* `use A\B\C;` */
} php_use_shape_t;

enum { PHP_NON_ASCII_MIN = 0x80 }; /* PHP identifiers admit any byte >= 0x80 */

static bool php_ident_byte(unsigned char c) {
    return c == '_' || isalnum(c) || c >= PHP_NON_ASCII_MIN;
}

static php_use_shape_t php_use_shape(const char *source_rel, const CBMImport *imp) {
    if (!source_rel || !imp || !imp->module_path ||
        cbm_language_for_filename(path_leaf(source_rel)) != CBM_LANG_PHP) {
        return PHP_USE_NONE;
    }
    const char *p = imp->module_path;
    if (p[0] == '\\') {
        p++;
    }
    if (!p[0]) {
        return PHP_USE_NONE;
    }
    bool qualified = false;
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\\') {
            qualified = true;
        } else if (!php_ident_byte(c)) {
            return PHP_USE_NONE;
        }
    }
    return qualified ? PHP_USE_NAMESPACED : PHP_USE_GLOBAL;
}

/* The next usable file of a namespace-map bucket (a '\n'-delimited list of
 * __file__ QNs): a PHP File node that is not the importing file. Advances
 * *cursor past the entry. */
static const cbm_gbuf_node_t *php_bucket_next(const cbm_pipeline_ctx_t *ctx, const char **cursor,
                                              const char *source_file_qn) {
    while (*cursor && **cursor) {
        const char *seg = *cursor;
        const char *eol = strchr(seg, '\n');
        size_t len = eol ? (size_t)(eol - seg) : strlen(seg);
        *cursor = eol ? eol + 1 : NULL;
        char qbuf[CBM_SZ_1K];
        if (len == 0 || len >= sizeof(qbuf)) {
            continue;
        }
        memcpy(qbuf, seg, len);
        qbuf[len] = '\0';
        const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(ctx->gbuf, qbuf);
        if (n && n->label && strcmp(n->label, "File") == 0 && node_in_php_file(n) &&
            (!source_file_qn || strcmp(n->qualified_name, source_file_qn) != 0)) {
            return n;
        }
    }
    return NULL;
}

/* The file of `bucket` that defines a symbol named `leaf`, or NULL. Exact:
 * the definition must live in that very file (same file_path). */
static const cbm_gbuf_node_t *php_bucket_declaring(const cbm_pipeline_ctx_t *ctx,
                                                   const char *bucket, const char *source_file_qn,
                                                   const char *leaf) {
    const cbm_gbuf_node_t **hits = NULL;
    int hit_count = 0;
    if (!bucket || cbm_gbuf_find_by_name(ctx->gbuf, leaf, &hits, &hit_count) != 0 || !hits) {
        return NULL;
    }
    const char *cursor = bucket;
    for (const cbm_gbuf_node_t *f = php_bucket_next(ctx, &cursor, source_file_qn); f;
         f = php_bucket_next(ctx, &cursor, source_file_qn)) {
        for (int i = 0; i < hit_count; i++) {
            const cbm_gbuf_node_t *h = hits[i];
            if (h && h->label && strcmp(h->label, "File") != 0 && h->file_path && f->file_path &&
                strcmp(h->file_path, f->file_path) == 0) {
                return f;
            }
        }
    }
    return NULL;
}

/* Dotted namespace key of a PHP namespaced name ("\A\B\C" -> "A.B.C").
 * False when it does not fit. */
static bool php_namespace_key(const char *module_path, char *key, size_t keysz) {
    const char *name = module_path[0] == '\\' ? module_path + 1 : module_path;
    size_t length = strlen(name);
    if (length == 0 || length >= keysz) {
        return false;
    }
    memcpy(key, name, length + 1);
    for (char *p = key; *p; p++) {
        if (*p == '\\') {
            *p = '.';
        }
    }
    return true;
}

/* Resolve a PHP namespaced `use` through the namespaces project files DECLARE.
 * `use A\B\C` names C in namespace A\B (or the namespace A\B\C itself, as an
 * alias): the target is the A\B file that defines C, else a file declaring
 * namespace A\B\C, else the first A\B file. A namespace no project PHP file
 * declares (Illuminate\, Spatie\, ...) is outside the project: the import
 * stays unresolved instead of binding by name to a same-named project symbol,
 * possibly in another language. */
static const cbm_gbuf_node_t *resolve_php_declared_use(const cbm_pipeline_ctx_t *ctx,
                                                       const char *source_file_qn,
                                                       const CBMImport *imp,
                                                       CBMHashTable *namespace_map) {
    char key[CBM_SZ_1K];
    if (!php_namespace_key(imp->module_path, key, sizeof(key))) {
        return NULL;
    }
    const char *full_bucket = (const char *)cbm_ht_get(namespace_map, key);
    char *dot = strrchr(key, '.');
    if (!dot) {
        return NULL;
    }
    *dot = '\0';
    const char *parent_bucket = (const char *)cbm_ht_get(namespace_map, key);
    const char *leaf = dot + 1;

    const cbm_gbuf_node_t *hit = php_bucket_declaring(ctx, parent_bucket, source_file_qn, leaf);
    if (!hit) {
        const char *cursor = full_bucket;
        hit = php_bucket_next(ctx, &cursor, source_file_qn);
    }
    if (!hit) {
        const char *cursor = parent_bucket;
        hit = php_bucket_next(ctx, &cursor, source_file_qn);
    }
    return hit;
}

const cbm_gbuf_node_t *cbm_pipeline_resolve_import_node(const cbm_pipeline_ctx_t *ctx,
                                                        const char *source_rel,
                                                        const char *source_file_qn,
                                                        const CBMImport *imp,
                                                        CBMHashTable *namespace_map) {
    if (!ctx || !imp || !imp->module_path) {
        return NULL;
    }

    /* Prefer exact file nodes for C/C++ includes so same-stem source or module
     * nodes do not steal the edge target. */
    const cbm_gbuf_node_t *header_target =
        resolve_header_include(ctx, source_rel, source_file_qn, imp->module_path);
    if (header_target) {
        return header_target;
    }
    if (is_c_family_source(source_rel)) {
        /* An #include names a file, never a symbol: <iterator> bound a nested
         * iterator class and <string.h> a class named string, and the call
         * fallback then took that class for an included one (upstream 0ca1826e). */
        const cbm_gbuf_node_t *t =
            resolve_import_strategies(ctx, source_rel, source_file_qn, imp, namespace_map, false);
        return t && t->label && strcmp(t->label, "File") == 0 ? t : NULL;
    }

    const php_use_shape_t php_use = php_use_shape(source_rel, imp);
    if (php_use == PHP_USE_NONE) {
        return resolve_import_strategies(ctx, source_rel, source_file_qn, imp, namespace_map,
                                         false);
    }
    /* A PHP namespaced `use` resolves only through declared namespaces when the
     * namespace map covers every project file. A global-namespace `use
     * Closure;`, the CALLS import map (no namespace map) and an incremental run
     * (map built from the changed files only) keep the generic strategies, but
     * a PHP `use` never binds to a non-PHP file (#1186). */
    if (php_use == PHP_USE_NAMESPACED && namespace_map && !ctx->namespace_map_partial) {
        return resolve_php_declared_use(ctx, source_file_qn, imp, namespace_map);
    }
    return resolve_import_strategies(ctx, source_rel, source_file_qn, imp, namespace_map, true);
}

/* Whether `file_qn` is one of the lines of a namespace-map bucket. */
static bool ns_bucket_has(const char *bucket, const char *file_qn) {
    size_t len = strlen(file_qn);
    for (const char *p = bucket; (p = strstr(p, file_qn)) != NULL; p += len) {
        if ((p == bucket || p[-1] == '\n') && (p[len] == '\0' || p[len] == '\n')) {
            return true;
        }
    }
    return false;
}

bool cbm_pipeline_php_base_type(const cbm_gbuf_t *gbuf, const char *project_name,
                                const CBMDefinition *def, int b, const cbm_gbuf_node_t **out) {
    *out = NULL;
    CBMHashTable *namespace_map = cbm_pipeline_get_nsmap();
    const char *fqn = def && def->php_base_fqns ? def->php_base_fqns[b] : NULL;
    char key[CBM_SZ_1K];
    if (!gbuf || !fqn || !namespace_map || !php_namespace_key(fqn, key, sizeof(key))) {
        return false;
    }
    char *dot = strrchr(key, '.');
    if (!dot || !dot[1]) {
        return false; /* a class of the global namespace */
    }
    *dot = '\0';
    const char *leaf = dot + 1;
    const char *bucket = (const char *)cbm_ht_get(namespace_map, key);
    const cbm_gbuf_node_t **hits = NULL;
    int hit_count = 0;
    if (!bucket || cbm_gbuf_find_by_name(gbuf, leaf, &hits, &hit_count) != 0 || !hits) {
        return true;
    }
    for (int i = 0; i < hit_count; i++) {
        const cbm_gbuf_node_t *hit = hits[i];
        if (!hit || !hit->file_path || !hit->qualified_name ||
            !cbm_label_is_type_like(hit->label) ||
            strcmp(hit->qualified_name, def->qualified_name) == 0 || !node_in_php_file(hit) ||
            (*out && strcmp((*out)->file_path, hit->file_path) <= 0)) {
            continue;
        }
        char *file_qn = cbm_pipeline_fqn_compute(project_name, hit->file_path, "__file__");
        if (file_qn && ns_bucket_has(bucket, file_qn)) {
            *out = hit;
        }
        free(file_qn);
    }
    return true;
}

/* True when a PHP `use` is PROVEN to name a symbol outside the project: a
 * namespaced name whose namespace (and parent namespace) no project file
 * declares, judged against a namespace map that covers every project file.
 * Exactly the imports resolve_php_declared_use leaves unresolved for lack of
 * a bucket; a self-only bucket or an unusable map is not proof (#1186). */
static bool php_import_known_absent(const cbm_pipeline_ctx_t *ctx, const char *rel,
                                    const CBMImport *imp, CBMHashTable *namespace_map) {
    if (!namespace_map || ctx->namespace_map_partial || !imp->local_name || !imp->local_name[0] ||
        php_use_shape(rel, imp) != PHP_USE_NAMESPACED) {
        return false;
    }
    const char *name = imp->module_path[0] == '\\' ? imp->module_path + 1 : imp->module_path;
    size_t length = strlen(name);
    if (name[0] == '\\' || name[length - 1] == '\\' || strstr(name, "\\\\")) {
        return false;
    }
    char key[CBM_SZ_1K];
    if (!php_namespace_key(imp->module_path, key, sizeof(key))) {
        return false;
    }
    if (cbm_ht_get(namespace_map, key)) {
        return false;
    }
    char *dot = strrchr(key, '.');
    if (!dot) {
        return false;
    }
    *dot = '\0';
    return cbm_ht_get(namespace_map, key) == NULL;
}

void cbm_pipeline_php_classify_imports(const cbm_pipeline_ctx_t *ctx, CBMFileResult *result,
                                       const char *rel, CBMHashTable *namespace_map) {
    if (!ctx || !result || !rel) {
        return;
    }
    result->php_vendor_names = NULL;
    result->php_vendor_qns = NULL;
    result->php_vendor_count = 0;
    if (!namespace_map || ctx->namespace_map_partial ||
        cbm_language_for_filename(path_leaf(rel)) != CBM_LANG_PHP || result->imports.count <= 0 ||
        !result->imports.items) {
        return;
    }
    int absent = 0;
    for (int i = 0; i < result->imports.count; i++) {
        if (php_import_known_absent(ctx, rel, &result->imports.items[i], namespace_map)) {
            absent++;
        }
    }
    if (absent == 0) {
        return;
    }
    /* NULL-terminated as well, so result compaction can relocate them. */
    const char **names =
        (const char **)cbm_arena_alloc(&result->arena, (size_t)(absent + 1) * sizeof(const char *));
    const char **qns =
        (const char **)cbm_arena_alloc(&result->arena, (size_t)(absent + 1) * sizeof(const char *));
    if (!names || !qns) {
        return; /* no evidence: the name fallbacks stay as they were */
    }
    int n = 0;
    for (int i = 0; i < result->imports.count && n < absent; i++) {
        const CBMImport *imp = &result->imports.items[i];
        if (!php_import_known_absent(ctx, rel, imp, namespace_map)) {
            continue;
        }
        char key[CBM_SZ_1K];
        if (!php_namespace_key(imp->module_path, key, sizeof(key))) {
            continue;
        }
        const char *qn = cbm_arena_strdup(&result->arena, key);
        if (!qn) {
            continue;
        }
        names[n] = imp->local_name;
        qns[n] = qn;
        n++;
    }
    names[n] = NULL;
    qns[n] = NULL;
    result->php_vendor_names = names;
    result->php_vendor_qns = qns;
    result->php_vendor_count = n;
}

/* The leading PHP identifier of `name` matches a proven vendor import. */
bool cbm_pipeline_php_vendor_name(const CBMFileResult *result, const char *name) {
    if (!result || !result->php_vendor_names || result->php_vendor_count <= 0 || !name ||
        name[0] == '\\') {
        return false;
    }
    size_t length = 0;
    while (php_ident_byte((unsigned char)name[length])) {
        length++;
    }
    if (length == 0) {
        return false;
    }
    for (int i = 0; i < result->php_vendor_count; i++) {
        const char *local = result->php_vendor_names[i];
        if (local && strlen(local) == length && strncmp(local, name, length) == 0) {
            return true;
        }
    }
    return false;
}

/* A PHP call on a vendor-imported name: `new Request(..)`, `Request::make(..)`
 * or a vendor `use function` call. Member calls are proven by the LSP row
 * (php_external_receiver) instead. */
bool cbm_pipeline_php_vendor_call(const CBMFileResult *result, const CBMCall *call) {
    if (!call || !call->callee_name || !cbm_pipeline_php_vendor_name(result, call->callee_name)) {
        return false;
    }
    size_t length = 0;
    while (php_ident_byte((unsigned char)call->callee_name[length])) {
        length++;
    }
    const char *rest = call->callee_name + length;
    return rest[0] == '\0' || strncmp(rest, "::", 2) == 0;
}

/* A PHP name reference (usage, base class) to a vendor-imported name. */
bool cbm_pipeline_php_vendor_ref(const CBMFileResult *result, const char *name) {
    if (!name || !cbm_pipeline_php_vendor_name(result, name)) {
        return false;
    }
    size_t length = 0;
    while (php_ident_byte((unsigned char)name[length])) {
        length++;
    }
    return name[length] == '\0';
}

/* ── Namespace map ───────────────────────────────────────────────── */

CBMHashTable *cbm_pipeline_namespace_map_build(const char *project_name,
                                               CBMFileResult *const *results,
                                               const char *const *rels, int count) {
    /* NULL means no namespace information (e.g. the CALLS import map), while
     * an empty map means no project file declares a namespace (#1186). */
    CBMHashTable *map = cbm_ht_create(CBM_SZ_64);
    if (!map) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        const CBMFileResult *r = results[i];
        if (!r || !r->namespace_name || !r->namespace_name[0] || !rels[i]) {
            continue;
        }
        char *file_qn = cbm_pipeline_fqn_compute(project_name, rels[i], "__file__");
        if (!file_qn) {
            continue;
        }
        /* Normalize the namespace key to dot-separated form so it matches the
         * dot-normalized lookups in cbm_pipeline_resolve_import_node (PHP uses
         * '\\', some grammars '::' or '/'). */
        char *key = strdup(r->namespace_name);
        if (!key) {
            free(file_qn);
            continue;
        }
        for (char *p = key; *p; p++) {
            if (*p == '\\' || *p == ':' || *p == '/') {
                *p = '.';
            }
        }
        /* Store ALL files declaring a namespace as a '\n'-delimited list so the
         * resolver can pick a non-importer sibling (see resolve loop). The hash
         * table does not copy keys, so the strdup'd key is owned by the map and
         * freed in ns_map_free_entry. */
        if (!cbm_ht_has(map, key)) {
            cbm_ht_set(map, key, file_qn); /* map owns key + file_qn */
        } else {
            /* Append to the existing list. Re-key with the STORED key pointer
             * (not our fresh strdup) so the map's key pointer never changes —
             * otherwise Verstable would adopt the new key and our free(key)
             * below would free the live key (use-after-free). */
            const char *stored_key = cbm_ht_get_key(map, key);
            const char *cur = (const char *)cbm_ht_get(map, key);
            char *combined = NULL;
            if (stored_key && cur) {
                size_t need = strlen(cur) + 1 + strlen(file_qn) + 1;
                combined = (char *)malloc(need);
                if (combined) {
                    snprintf(combined, need, "%s\n%s", cur, file_qn);
                    void *prev = cbm_ht_set(map, stored_key, combined);
                    free(prev); /* old value string */
                }
            }
            free(key);     /* our fresh strdup — never stored */
            free(file_qn); /* content copied into combined */
        }
    }
    return map;
}

static void ns_map_free_entry(const char *key, void *value, void *ud) {
    (void)ud;
    free((void *)key); /* strdup'd in cbm_pipeline_namespace_map_build */
    free(value);
}

void cbm_pipeline_namespace_map_free(CBMHashTable *map) {
    if (!map) {
        return;
    }
    cbm_ht_foreach(map, ns_map_free_entry, NULL);
    cbm_ht_free(map);
}

struct declaring_file_info_t {
    const char *namespace_name;
    std::string module_qn;
    std::vector<const cbm_gbuf_node_t *> nodes; /* one name below the module */
};

struct declared_names_build_t {
    std::unordered_map<std::string_view, declaring_file_info_t> files; /* rel path -> */
};

/* Collect the definitions whose QN is <module QN>.<Name>, a Kotlin `val`
 * included. */
static void declared_names_visit(const cbm_gbuf_node_t *node, void *userdata) {
    declared_names_build_t *b = (declared_names_build_t *)userdata;
    if (!node || !node->label || !node->qualified_name || !node->file_path || !node->name ||
        strcmp(node->label, "Module") == 0 || strcmp(node->label, "File") == 0 ||
        (!import_targetable_label(node->label) && strcmp(node->label, "Variable") != 0) ||
        cbm_node_props_generated(node->properties_json)) {
        return;
    }
    auto it = b->files.find(node->file_path);
    if (it == b->files.end()) {
        return;
    }
    const std::string &module = it->second.module_qn;
    const char *qn = node->qualified_name;
    if (strncmp(qn, module.c_str(), module.size()) == 0 && qn[module.size()] == '.' &&
        !strchr(qn + module.size() + SKIP_ONE, '.')) {
        it->second.nodes.push_back(node);
    }
}

/* Record one file's top-level names. A nested Kotlin type has the QN of a
 * top-level one (`Dns.Request` is <module>.Request), so a definition inside the
 * lines of a type of the same file is left out. */
static void declared_names_add_file(cbm_declared_names_t *names, const cbm_gbuf_node_t *file,
                                    declaring_file_info_t &info) {
    std::sort(info.nodes.begin(), info.nodes.end(),
              [](const cbm_gbuf_node_t *a, const cbm_gbuf_node_t *b) {
                  return a->start_line != b->start_line ? a->start_line < b->start_line
                                                        : a->end_line > b->end_line;
              });
    const cbm_gbuf_node_t *outer = NULL; /* the last type that is not inside another */
    for (const cbm_gbuf_node_t *node : info.nodes) {
        if (outer && node->end_line <= outer->end_line &&
            (node->start_line > outer->start_line || node->end_line < outer->end_line)) {
            continue;
        }
        if (cbm_label_is_type_like(node->label)) {
            outer = node;
        }
        std::vector<const cbm_gbuf_node_t *> &declaring =
            names->files[std::string(info.namespace_name) + "." + node->name];
        if (declaring.empty() || declaring.back() != file) { /* overloads of one file */
            declaring.push_back(file);
        }
    }
}

CBMHashTable *cbm_pipeline_import_maps_build(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                             CBMFileResult *const *results, int count) {
    std::unordered_map<std::string_view, const CBMFileResult *> extracted;
    std::vector<const char *> rels;
    std::vector<const CBMFileResult *> all;
    std::vector<CBMLanguage> languages;
    bool declaration_importer = false;
    if (ctx->project_file_count > 0) {
        for (int i = 0; i < count; i++) {
            extracted[files[i].rel_path] = results[i];
        }
    }
    auto add = [&](const cbm_file_info_t &file, const CBMFileResult *result) {
        rels.push_back(file.rel_path);
        all.push_back(result);
        languages.push_back(file.language);
    };
    for (int i = 0; i < ctx->project_file_count; i++) {
        const cbm_file_info_t &file = ctx->project_files[i];
        auto it = extracted.find(file.rel_path);
        add(file, it != extracted.end() ? it->second : ctx->project_results[i]);
    }
    for (int i = 0; i < count; i++) {
        declaration_importer =
            declaration_importer || cbm_import_names_declaration(files[i].language);
        if (ctx->project_file_count <= 0) {
            add(files[i], results[i]);
        }
    }
    int total = (int)all.size();
    CBMHashTable *map = cbm_pipeline_namespace_map_build(
        ctx->project_name, (CBMFileResult *const *)all.data(), rels.data(), total);

    /* Only Java and Kotlin imports read the names; a project without such an
     * importer pays nothing for them. */
    if (declaration_importer) {
        ctx->declared_names = new cbm_declared_names();
        declared_names_build_t build;
        for (int i = 0; i < total; i++) {
            if (!all[(size_t)i] || !all[(size_t)i]->namespace_name ||
                !all[(size_t)i]->namespace_name[0]) {
                continue;
            }
            CBMLanguage lang = languages[(size_t)i];
            char *module = cbm_pipeline_fqn_module_dir(
                ctx->project_name, rels[(size_t)i], lang == CBM_LANG_JAVA || lang == CBM_LANG_GO);
            if (module) {
                build.files[rels[(size_t)i]] = {all[(size_t)i]->namespace_name, module, {}};
            }
            free(module);
        }
        cbm_gbuf_foreach_node(ctx->gbuf, declared_names_visit, &build);
        for (int i = 0; i < total; i++) {
            auto it = build.files.find(rels[(size_t)i]);
            if (it == build.files.end() || it->second.nodes.empty()) {
                continue;
            }
            char *file_qn =
                cbm_pipeline_fqn_compute(ctx->project_name, rels[(size_t)i], "__file__");
            const cbm_gbuf_node_t *file = file_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, file_qn) : NULL;
            free(file_qn);
            if (file && file->file_path) {
                declared_names_add_file(ctx->declared_names, file, it->second);
            }
        }
    }
    return map;
}

void cbm_pipeline_declared_names_free(cbm_pipeline_ctx_t *ctx) {
    delete ctx->declared_names;
    ctx->declared_names = NULL;
}
