#include "foundation/constants.h"
/*
 * pipeline_internal.h — Internal pipeline state shared between pass files.
 *
 * NOT a public header. Only included by pipeline.c and pass_*.c files.
 * Exposes the pipeline context struct for direct field access by passes.
 */
#ifndef CBM_PIPELINE_INTERNAL_H
#define CBM_PIPELINE_INTERNAL_H

#include "pipeline/pipeline.h"
#include "pipeline/path_alias.h"
#include "graph_buffer/graph_buffer.h"
#include "discover/discover.h"
#include "foundation/hash_table.h"
#include "cbm.h"
#include "lsp/go_lsp.h" /* CBMLSPDef for cbm_parallel_resolve cross-LSP inputs */
#include "foundation/cbm_atomic.h"
#include "service_patterns.h" /* cbm_svc_kind_t */
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Shared pipeline constants ─────────────────────────────────── */

/* Maximum byte budget for tree-sitter extraction per file */
#define CBM_EXTRACT_BUDGET 5000000

/* Route node QN buffer size (must fit __route__METHOD__/full/url/path) */
#define CBM_ROUTE_QN_SIZE 768

/* Canonicalize route-path parameter placeholders (":id", "{id}", "<id>",
 * "${...}") to a single "{}" token so that client call sites and server
 * handlers rendezvous on the same Route QN regardless of framework syntax.
 * Parameter names are intentionally discarded ("/u/{id}" and "/u/{slug}" both
 * canonicalize to "/u/{}"). The result never exceeds the input length, so
 * out_sz >= strlen(in) + 1 always suffices. Returns out. */
const char *cbm_route_canon_path(const char *in, char *out, size_t out_sz);

/* True when a graph node is a structural directory container (Folder/Project)
 * rather than a code node. In a directory-based-module language (Java/Go, see
 * cbm_lang_module_is_dir) a file's module QN equals its directory QN, so an
 * enclosing-scope lookup for a CLASS-LEVEL usage/call (enclosing_func_qn ==
 * module_qn) resolves to the ONE Folder/Project node shared by every file in
 * that package. Sourcing an edge there conflates all same-package files into a
 * single source node with an arbitrary file_path (#787). Source-node finders
 * must treat such a hit as a miss and fall back to the per-file File node. */
static inline bool cbm_pipeline_node_is_dir_container(const cbm_gbuf_node_t *node) {
    return node && node->label &&
           (strcmp(node->label, "Folder") == 0 || strcmp(node->label, "Project") == 0);
}

/* Time unit conversions */
#define CBM_NS_PER_SEC 1000000000LL
#define CBM_US_PER_SEC 1000000LL
#define CBM_MS_PER_SEC 1000.0
#define CBM_US_PER_SEC_F 1e6

/* ── Stem collisions (upstream f96001f4) ─────────────────────────── */

/* A file and the directory beside it share a stem (`pkg/foo.sh` beside
 * `pkg/foo/`): the file's Module QN equals the directory's Folder QN, and the
 * graph buffer keeps only the Folder. One side yields:
 * - the Folder, spelled `proj.pkg.foo/` (cbm_stem_marks_folder_qn);
 * - but a Java/Go package directory keeps its plain QN -- it IS their module,
 *   and their imports resolve to it -- so there the file's Module yields,
 *   spelled `proj.pkg.foo#sh` (cbm_stem_marks_module_qn).
 * Symbol QNs never change. Built from the discovered files once per run,
 * read-only while extraction workers consult it. */
typedef struct {
    CBMArena arena;               /* owns the QN keys of both tables */
    CBMHashTable *module_qns;     /* Module QNs of files outside Java/Go */
    CBMHashTable *dir_module_qns; /* Module QNs of Java/Go files: their package dirs */
} cbm_stem_marks_t;

void cbm_stem_marks_init(cbm_stem_marks_t *m, const char *project, const cbm_file_info_t *files,
                         int file_count);
void cbm_stem_marks_free(cbm_stem_marks_t *m);
/* rel_dir's Folder QN, marked when it must yield, written into buf; NULL
 * when it does not fit. */
const char *cbm_stem_marks_folder_qn(const cbm_stem_marks_t *m, const char *project,
                                     const char *rel_dir, char *buf, size_t buf_size);
/* The QN a file's Module definition takes: `qn#ext` when it must yield,
 * written into buf; qn itself otherwise (and when m is NULL). */
const char *cbm_stem_marks_module_qn(const cbm_stem_marks_t *m, const char *qn,
                                     const char *rel_path, CBMLanguage lang, char *buf,
                                     size_t buf_size);
/* True when the stem-collision spelling of the two file sets can differ for
 * a directory or Module that the incremental route would not re-spell: some
 * file present in only one set takes part in a collision in either set. The
 * incremental route never rebuilds Folder nodes, so such a run must rebuild
 * fully. Paths in `old_paths` have unknown language (treated as non-Java/Go
 * stems, the conservative side). */
bool cbm_stem_marks_set_changed(const char *project, const cbm_file_info_t *files, int file_count,
                                const char *const *old_paths, int old_count);

/* ── Pipeline context (internal) ─────────────────────────────────── */

/* Per-worker manifest collection entry. */
typedef struct {
    char *pkg_name;   /* heap: "@myorg/pkg", "github.com/foo/bar" */
    char *entry_rel;  /* heap: "packages/pkg/src/index" (no extension) */
    char *source_rel; /* heap: the manifest file that yielded this entry; NULL if hand-built */
    int source_seq;   /* position among that manifest's entries, in the parser's order */
    /* A registry dependency a package.json declares, named by pkg_name; entry_rel is NULL. */
    bool npm_dependency;
} cbm_pkg_entry_t;

/* Growable array of package entries (per-worker, no thread contention). */
typedef struct {
    cbm_pkg_entry_t *items;
    int count;
    int cap;
} cbm_pkg_entries_t;

void cbm_pkg_entries_init(cbm_pkg_entries_t *e);
void cbm_pkg_entries_free(cbm_pkg_entries_t *e);

/* Shared context passed to each pass function.
 * Derived from cbm_pipeline_t fields during run. */
/* compile_commands.json flag index (opaque) — pass_compile_commands.c. */
/* The files that declare each package's top-level names (pass_pkgmap.cpp); see
 * cbm_pipeline_import_maps_build. */
typedef struct cbm_declared_names cbm_declared_names_t;
typedef struct cbm_cc_index cbm_cc_index_t;

typedef struct {
    const char *project_name; /* borrowed from pipeline */
    const char *repo_path;    /* borrowed from pipeline */
    cbm_gbuf_t *gbuf;         /* owned by pipeline */
    cbm_registry_t *registry; /* owned by pipeline */
    atomic_int *cancelled;    /* pointer to pipeline's cancelled flag */
    cbm_pipeline_t *pipeline; /* back-pointer for recording per-file skips
                               * (Stage 2 / Track B). May be NULL on paths that
                               * don't record; cbm_pipeline_add_file_error is
                               * NULL-safe. */
    int mode;                 /* cbm_index_mode_t (0=full, 1=moderate, 2=fast, 3=advanced) */

    /* Extraction result cache (sequential pipeline optimization).
     * When non-NULL, pass_definitions stores results here instead of freeing,
     * and pass_calls/usages/semantic reuse cached results instead of re-extracting.
     * Indexed by file position in the files[] array. Owned by pipeline.c. */
    CBMFileResult **result_cache;
    void *result_store; // Optional run-local cbm::ResultStore; cache holds owned summaries.
    /* Optional caller-owned array of file_count SHA-256 hex buffers (65 bytes
     * each). Extraction writes the digest of the exact bytes it parsed before
     * freeing or spilling those bytes. */
    char *source_sha256;

    /* Build-tool path aliases (tsconfig/jsconfig today; webpack/vite-style
     * configs are an easy follow-on). NULL when no usable configs were found.
     * Owned by pipeline.c / pipeline_incremental.c. */
    const cbm_path_alias_collection_t *path_aliases;

    /* compile_commands.json flag index (C/C++ defines + include paths).
     * NULL when absent. Owned by pipeline.c. */
    const cbm_cc_index_t *cc_index;

    /* Directory subtrees excluded during discovery. Borrowed from pipeline.c. */
    char **excluded_dirs;
    int excluded_count;

    /* Stem collisions of the discovered files: which Module definitions take
     * `qn#ext`. Borrowed for the extraction phase; NULL elsewhere. */
    const cbm_stem_marks_t *stem_marks;

    /* Sequential cross-LSP registry arena. The lsp_cross pass builds its
     * shared per-language registries here; resolved_calls entries may BORROW
     * strings owned by these registries, and the later calls pass still
     * reads them — so the arena is OWNED and destroyed by
     * run_sequential_pipeline AFTER all passes, never by the lsp_cross pass
     * itself (destroying at pass end was a use-after-free in pass_calls).
     * Mirrors the parallel path, where cross_lsp_arena outlives the fused
     * resolve. */
    CBMArena seq_cross_arena;
    bool seq_cross_arena_live;
    /* Sequential lsp_cross only: the per-file module-QN strings the collected
     * defs (and through them the shared cross registries in seq_cross_arena)
     * borrow. The registries outlive the pass so pass_calls can read borrowed
     * strings — these must too. Ownership transfers here at the end of the
     * pass; released beside the arena. Freeing them at pass end was a
     * use-after-free first observable on the real-repo corpus tier. */
    char **seq_cross_def_modules;
    int seq_cross_def_module_count;

    /* True when the namespace map is built from a SUBSET of the project's
     * files (an incremental run without the stored files). Such a map
     * cannot prove that a PHP namespace is undeclared, so PHP `use` imports
     * keep the generic (PHP-only) strategies and no vendor evidence is
     * recorded (#1186). */
    bool namespace_map_partial;

    /* Called once per run when every definition node exists and before the
     * first import is resolved. An incremental run re-links the unchanged
     * files' IMPORTS edges into re-parsed files there: a Python package's
     * re-exports are read from the edges of its __init__.py. NULL: nothing. */
    void (*before_imports)(void *data);
    void *before_imports_data;

    /* An incremental run: the project's files in discovery order and the stored
     * definitions of the unchanged ones (NULL for a file this run extracts, and
     * files of a family no changed file belongs to are left out). The import
     * maps cover them, so an edited file's imports are those of a full index. */
    const cbm_file_info_t *project_files;
    CBMFileResult *const *project_results;
    int project_file_count;

    /* The top-level names of the declared packages, while imports are resolved
     * (cbm_pipeline_import_maps_build); NULL when no Java or Kotlin file is
     * among the importers. */
    cbm_declared_names_t *declared_names;

    /* `result_cache` already holds what the files gave (NULL: nothing):
     * cbm_pipeline_pass_definitions then reads no file. An incremental run
     * extracts first and decides after that which files it has to resolve. */
    bool results_ready;
} cbm_pipeline_ctx_t;

static inline int cbm_pipeline_relpath_is_excluded(const char *rel_path, char *const *excluded_dirs,
                                                   int excluded_count) {
    if (!rel_path || rel_path[0] == '\0' || !excluded_dirs || excluded_count <= 0) {
        return 0;
    }
    for (int i = 0; i < excluded_count; i++) {
        const char *excluded = excluded_dirs[i];
        if (!excluded || excluded[0] == '\0') {
            continue;
        }
        size_t n = strlen(excluded);
        if (strncmp(rel_path, excluded, n) == 0 && (rel_path[n] == '\0' || rel_path[n] == '/')) {
            return SKIP_ONE;
        }
    }
    return 0;
}

/* Get the current pipeline's package map (NULL if none). */
CBMHashTable *cbm_pipeline_get_pkgmap(void);
void cbm_pipeline_set_pkgmap(CBMHashTable *map);

/* A definition's decorator route (def->route_path, e.g. a FastAPI @app.get or a
 * Spring @GetMapping handler): upsert its Route node and the definition ->
 * Route HANDLES edge. Both resolvers call it per DEFINITION at node creation
 * (pass_parallel.cpp, pass_definitions.cpp), so overloads sharing one QN -- a
 * GET form action and its POST submit -- each keep their route; the merged
 * node properties hold only one of them (upstream 2ecf202b). Defined in
 * pass_route_nodes.cpp. */
void cbm_pipeline_emit_def_route(cbm_gbuf_t *gb, int64_t func_id, const CBMDefinition *def,
                                 const char *rel);

/* Get the current pipeline's declared-package map (NULL if none): the
 * namespace/package -> File-QN map built by cbm_pipeline_namespace_map_build
 * from every indexed file's own `package`/`namespace`/`using` declaration.
 * The import passes build it to resolve namespace imports and then publish it
 * here (freeing any previous one), so the call passes can ask whether a
 * package-path specifier names a package the tree itself declares (#1355).
 * Set before resolve starts, read only afterwards; freed where the pkgmap is. */
CBMHashTable *cbm_pipeline_get_nsmap(void);
void cbm_pipeline_set_nsmap(CBMHashTable *map);
/* Free the current declared-package map and clear it. */
void cbm_pipeline_clear_nsmap(void);

/* Unified module resolver: relative → pkgmap → fqn_module fallback.
 * Handles bare specifiers via pkgmap lookup with prefix matching.
 * Caller must free() the returned string. */
char *cbm_pipeline_resolve_module(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                  const char *module_path);

/* In the properties of an IMPORTS edge: the import binds no name
 * (`import './x'`, a re-export, `require('x').y`), so its local_name is only the
 * path's last segment (CBMImport.local_name_synthesized). An import of that very
 * name with the same target shares the edge and wins: the graph buffer keeps the
 * greater text (edge_props_should_replace). */
#define CBM_IMPORT_PROP_STAND_IN "\"binds\":false"

/* In the properties of an IMPORTS edge: the import is `const { m: c } = require('./x')`
 * (CBMImport.require_member) and this is `m`. The sign, too, that a CommonJS file may pass
 * the name on: an ES import does not export what it imports. */
#define CBM_IMPORT_PROP_MEMBER "\"member\":\""

/* The properties of the IMPORTS edge of `imp`, written to `buf`; valid JSON always. */
const char *cbm_pipeline_import_props(const CBMImport *imp, char *buf, size_t size);

/* The key such an import has in an import map. It matches no callee, while the
 * module it names stays in the map as one the file reaches: a call by a
 * destructured name (`const { f } = require('./x')`) is resolved with that. */
#define CBM_IMPORT_KEY_STAND_IN ""

/* Resolve an import to its in-graph target node, or NULL if unresolvable.
 *
 * Resolution order (first hit wins):
 *   1. Module-path resolution (relative / pkgmap / fqn_module) → existing node.
 *      This preserves the behavior for Python/TS/Go whose module path maps
 *      directly to a sibling Module/File QN.
 *   2. namespace_map[module_path-prefix] → File node QN (Java/Kotlin/C#/PHP
 *      `using`/`import` of a NAMESPACE that the path-based QN cannot express).
 *   3. Symbol-name fallback: the import's last path segment matched against an
 *      in-graph definition node of the same simple name in a different file
 *      (Rust `use crate::util::helper`, Java `import com.example.Util`, ...).
 *
 * A Java or Kotlin import (cbm_import_names_declaration) stops after step 1:
 * its target is the file that declares the imported name, or none.
 *
 * `namespace_map` may be NULL (skips step 2 and that rule).  `source_file_qn` is
 * the importing file's __file__ QN, used to avoid self-imports in step 3. */
const cbm_gbuf_node_t *cbm_pipeline_resolve_import_node(const cbm_pipeline_ctx_t *ctx,
                                                        const char *source_rel,
                                                        const char *source_file_qn,
                                                        const CBMImport *imp,
                                                        CBMHashTable *namespace_map);

/* The order in which the files' imports are resolved: Python packages'
 * `__init__.py` first, each after those of the packages it imports a name
 * from (else the deepest first), then the other files as given. An import from
 * a package follows the re-exports in its `__init__.py`, which are that file's
 * IMPORTS edges. `results` holds what each file gave (entries may be NULL).
 * Both drivers use it. Returns `file_count` indexes the caller frees, or NULL
 * without memory: then take the files as given. */
int *cbm_pipeline_import_order(const cbm_file_info_t *files, int file_count,
                               CBMFileResult *const *results);

/* `from django.db.models import Count` reaches the package as well as the class
 * it re-exports from another file: link the package's Folder too, or a name
 * guess in the importing file no longer prefers the package's definitions. The
 * local name of that edge is the dotted path as written, which no callee spells.
 * No-op for any other import. */
void cbm_pipeline_link_import_package(const cbm_pipeline_ctx_t *ctx,
                                      const cbm_gbuf_node_t *source_file, const char *source_rel,
                                      const CBMImport *imp, const cbm_gbuf_node_t *target);

/* What a Rust `use` names through what another module imports: `pub use`, or
 * the parent's own imports (`use super::Settings;`). For an import that
 * cbm_pipeline_resolve_import_node leaves without a target; reads the IMPORTS
 * edges, so all of them must be in the graph buffer. NULL when nothing does. */
const cbm_gbuf_node_t *cbm_pipeline_rust_reexport(const cbm_pipeline_ctx_t *ctx,
                                                  const char *source_rel, const CBMImport *imp);

/* Add the IMPORTS edges of the files' Rust imports that only
 * cbm_pipeline_rust_reexport resolves. Both drivers call it once every other
 * IMPORTS edge is in. Returns how many it added. */
int cbm_pipeline_link_rust_reexports(const cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                     int file_count, CBMFileResult *const *results);

/* Whether a Cargo.toml of the tree declares a library crate of this name. */
bool cbm_pipeline_rust_crate_in_tree(const char *name);

/* Resolve a Method's parent type when its rel_path-derived parent QN does not
 * match a node (out-of-line / cross-file definitions: Go methods declared in a
 * different file from the receiver type, C++ methods split across .h/.cpp).
 * Falls back to a by-name lookup over type-like nodes, returning a match ONLY
 * when it is unique — so an ambiguous name never mis-attributes the method.
 * C++ first takes the one type whose QN is `parent_qn` with more namespaces in
 * it: `using namespace app; void Disk::Sync() {}` names `<module>.Disk` where
 * the header of that module declares `<module>.app.Disk`. */
const cbm_gbuf_node_t *cbm_pipeline_resolve_method_parent(const cbm_gbuf_t *gb,
                                                          const char *parent_qn, CBMLanguage lang);

/* PHP vendor evidence (#1186). On a run whose namespace map covers every
 * project file, cbm_pipeline_php_classify_imports records on `result` the
 * `use` imports whose namespace no project file declares — names outside the
 * project (Illuminate\, Spatie\, ...). Both IMPORTS writers call it; the
 * resolve passes then keep such names out of every name-only fallback. The
 * arrays live in result->arena; NULL means no evidence. */
void cbm_pipeline_php_classify_imports(const cbm_pipeline_ctx_t *ctx, CBMFileResult *result,
                                       const char *rel, CBMHashTable *namespace_map);
bool cbm_pipeline_php_vendor_name(const CBMFileResult *result, const char *name);
bool cbm_pipeline_php_vendor_call(const CBMFileResult *result, const CBMCall *call);
bool cbm_pipeline_php_vendor_ref(const CBMFileResult *result, const char *name);
/* The project type that base `b` of `def` names by its full name
 * (CBMDefinition.php_base_fqns). True when that decides the base: *out is the
 * type, or NULL when no project file declares it (a vendor class), which must
 * not bind a namesake. False (not PHP, a global name, no namespace map): keep
 * the lookup by short name. */
bool cbm_pipeline_php_base_type(const cbm_gbuf_t *gbuf, const char *project_name,
                                const CBMDefinition *def, int b, const cbm_gbuf_node_t **out);

/* Build a namespace → File-node-QN map from a set of extraction results.
 * Each result that declared a namespace/package contributes one entry keyed by
 * the namespace string (e.g. "App.Utils", "com.example").  Returns NULL when no
 * results declared a namespace.  Caller frees via cbm_pipeline_namespace_map_free. */
CBMHashTable *cbm_pipeline_namespace_map_build(const char *project_name,
                                               CBMFileResult *const *results,
                                               const char *const *rels, int count);
void cbm_pipeline_namespace_map_free(CBMHashTable *map);

/* The maps the imports of `files` are resolved with, built when every
 * definition node exists: returns the namespace map of the project (this run's
 * results and ctx->project_results) and sets ctx->declared_names. Both import
 * passes call it, and drop the second with cbm_pipeline_declared_names_free
 * when their imports are done. */
CBMHashTable *cbm_pipeline_import_maps_build(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                             CBMFileResult *const *results, int count);
void cbm_pipeline_declared_names_free(cbm_pipeline_ctx_t *ctx);

/* Whether an import of this language names a declaration through its package
 * alone (Java, Kotlin): the file declaring it is the target, and a package no
 * file of the project declares has none. */
bool cbm_import_names_declaration(CBMLanguage lang);

/* Parse a manifest file and collect pkg entries. Returns true if basename matched. */
bool cbm_pkgmap_try_parse(const char *basename, const char *rel_path, const char *source,
                          int source_len, cbm_pkg_entries_t *entries);

/* Merge per-worker entries into a hash table. Returns NULL if no entries. */
CBMHashTable *cbm_pkgmap_build(cbm_pkg_entries_t *worker_entries, int worker_count,
                               const char *project_name);

/* Build pkgmap by reading manifest files from the files array (sequential path). */
int cbm_pkgmap_scan_repo(const char *repo_path, cbm_pkg_entries_t *entries, char **excluded_dirs,
                         int excluded_count);
CBMHashTable *cbm_pkgmap_build_from_repo(const char *repo_path, const cbm_file_info_t *files,
                                         int file_count, const char *project_name,
                                         char **excluded_dirs, int excluded_count);
CBMHashTable *cbm_pkgmap_build_from_files(const cbm_file_info_t *files, int file_count,
                                          const char *project_name);

/* Free pkgmap and all owned strings. */
void cbm_pkgmap_free(CBMHashTable *pkgmap);

/* Check cancellation. Returns non-zero if cancelled. */
static inline int cbm_pipeline_check_cancel(const cbm_pipeline_ctx_t *ctx) {
    return atomic_load(ctx->cancelled) ? CBM_NOT_FOUND : 0;
}

/* ── Testable helpers ────────────────────────────────────────────── */

/* #1934: whether the import resolver's name-guess fallbacks -- Strategy 1b
 * (sibling file; its label filter admits symbols) and Strategy 3 (symbol
 * name) -- may run for imports from this language. False for Go: an import
 * path names a package, never a symbol, so a Strategy-1 miss means the import
 * is external and the correct result is no edge. Pure; exercised through
 * ei_go_import_never_binds_symbol. */
bool cbm_import_symbol_fallback_allowed(CBMLanguage lang);

/* #2127: true when the module segments preceding `name` in a Python import
 * path (`unittest.mock.patch` -> unittest, mock) occur, in order, among the
 * enclosing segments of `hit_qn`. Leading relative dots and ` as alias` are
 * ignored; a path with no module chain before `name` always matches. Gates
 * the import resolver's symbol-name fallback for Python. */
bool cbm_python_import_path_matches_qn(const char *module_path, const char *name,
                                       const char *hit_qn);

/* True when `path` names a Python source file by its extension (`.py`, `.pyi`,
 * `.pyw`). The route-handler lookups use it to gate the Python lexical step
 * (#1548) where no language is threaded through. */
static inline bool cbm_pipeline_path_is_python(const char *path) {
    const char *dot = path ? strrchr(path, '.') : NULL;
    return dot && (strcmp(dot, ".py") == 0 || strcmp(dot, ".pyi") == 0 || strcmp(dot, ".pyw") == 0);
}

/* #2127: true when the callee's root identifier is bound by the file's Python
 * imports and every such binding is EXTERNAL (no IMPORTS edge from `rel_path`
 * in `gbuf` carries its local name; NULL gbuf = none) with a module chain that
 * contradicts `resolved_qn`. Feeds cbm_suppress_weak_import_bound_call at both
 * resolver call sites. */
bool cbm_python_import_binding_contradicts(const CBMImportArray *imports, const char *callee_name,
                                           const char *resolved_qn, const cbm_gbuf_t *gbuf,
                                           const char *project_name, const char *rel_path);

/* #1355 at both resolver call sites: cbm_suppress_external_import_shadow
 * with the current pipeline's package and declared-package maps, gated by
 * language in ONE place. Python is excluded: its own #2127 guard above owns
 * external imports there. Joined to drop_plain_call, so only the plain-CALLS
 * fall-through is suppressed and route/HTTP/config classification still runs. */
bool cbm_suppress_external_import_call(CBMLanguage lang, const char *callee_name,
                                       const char *strategy, const CBMImportArray *file_imports,
                                       const char **import_map_keys, int import_map_count);

/* A Go file's LSP rows by call site, built on the first question about one: a
 * scan of every row per call is quadratic in a large generated file. Zero it
 * before use, free it after the file. */
typedef struct {
    uint64_t *keys; /* sorted: call-site byte << 32 | row number */
    int count;
    bool built;
} cbm_pipeline_go_sites_t;
void cbm_pipeline_go_sites_free(cbm_pipeline_go_sites_t *sites);

/* Go: a selector call bound by name alone (unique_name, same_module) whose
 * receiver type or package the LSP rows of this call place outside the project:
 * `ctx.Done()` on a context.Context is not this project's Done, and
 * `time.Now()` not a Now of the caller's own package (upstream 87826359). Also
 * one bound through an import whose operand is a local of that name and of
 * unknown type (`meta, err := meta.Accessor(o); meta.SetNamespace(ns)`). False
 * when the type is unknown or any row names a project package. Both resolvers
 * call it, joined to drop_plain_call. */
bool cbm_pipeline_go_name_guess_foreign(cbm_pipeline_go_sites_t *sites,
                                        const CBMResolvedCallArray *rows, const CBMCall *call,
                                        const char *strategy, const CBMImportArray *imports,
                                        const char **imp_keys, int imp_count,
                                        const cbm_registry_t *registry, const cbm_gbuf_t *gbuf,
                                        const char *project_name);

/* Base-class twin: true when a Python base spelling (`unittest.TestCase`,
 * `TestCase` under `from unittest import TestCase`, `ut.TestCase` under
 * `import unittest as ut`) is bound by an EXTERNAL import whose chain
 * contradicts `base_qn` -- the INHERITS / embedded-type resolution must then
 * leave the base unresolved. False for every other language. Shared by
 * pass_semantic.c, pass_parallel.c and pass_lsp_cross.c. */
bool cbm_python_external_base_contradicts(CBMLanguage lang, const CBMImportArray *imports,
                                          const char *base_spelling, const char *base_qn,
                                          const cbm_gbuf_t *gbuf, const char *project_name,
                                          const char *rel_path);

/* Check if a file path is worth tracking for git history analysis. */
bool cbm_is_trackable_file(const char *path);

/* True when a graph-buffer node carries is_test:true in its properties JSON.
 * The incremental registry seed has only the persisted node, not the
 * CBMDefinition the definition passes hand to the registry, and both must give
 * the registry the same verdict for the same symbol (upstream f4efd0b8). */
bool cbm_node_is_test(const cbm_gbuf_node_t *n);

/* The test verdict of the code making a reference, by the same three rules the
 * registry ranks candidates with: the extractor's verdict stored on the
 * caller's node (cbm_node_is_test), the extractor's file rule
 * (cbm_is_test_file on `rel` and `lang`) and the test-double path rule
 * (cbm_registry_test_double_path). Both call resolvers and both reference
 * resolvers ask it, so full and incremental indexes agree (upstream 799e8cd5). */
bool cbm_pipeline_caller_is_test(const cbm_gbuf_node_t *source, const char *rel, CBMLanguage lang);

/* The test scope the registry waives its test penalty in for this caller, as
 * a QN prefix written into `buf`; NULL for production code (or a scope that
 * does not fit). Below a test root directory (test/, tests/, spec/, specs/,
 * __tests__/) it is the root plus the next directory -- the test package or
 * app (`proj.tests.custom_managers`); a file directly in the root, or a test
 * outside any root (`db/skiplist_test.cc`), scopes to its own directory. */
const char *cbm_pipeline_caller_test_scope(const cbm_gbuf_node_t *source, const char *project,
                                           const char *rel, CBMLanguage lang, char *buf,
                                           size_t cap);

/* Check if a function name looks like a test function (language-agnostic). */
bool cbm_is_test_func_name(const char *name);

/* Coupling result from computeChangeCoupling */
typedef struct {
    char file_a[CBM_SZ_512];
    char file_b[CBM_SZ_512];
    int co_change_count;
    double coupling_score;
    /* Unix epoch of the most recent commit that touched both files together.
     * 0 when no timestamp was available (e.g. older callers / popen path
     * without %ct). */
    long long last_co_change;
} cbm_change_coupling_t;

/* Commit data for coupling analysis */
typedef struct {
    char **files;
    int count;
    /* Unix epoch of the commit. 0 means unknown — coupling computation
     * still works but last_co_change on the resulting edge will be 0. */
    long long timestamp;
} cbm_commit_files_t;

/* Per-file temporal metadata. Populated alongside change-coupling so File
 * nodes can carry change_count and last_modified for hotspot / risk
 * analysis queries. */
typedef struct {
    char file_path[CBM_SZ_512];
    int change_count;
    long long last_modified; /* unix epoch of most recent commit */
} cbm_file_temporal_t;

/* Compute change coupling from commit history.
 * Returns number of couplings written to out (up to max_out).
 * Caller owns out[]. */
int cbm_compute_change_coupling(const cbm_commit_files_t *commits, int commit_count,
                                cbm_change_coupling_t *out, int max_out);

/* Go-style implicit interface satisfaction on graph buffer.
 * Finds Interface nodes, matches method sets against Class nodes,
 * creates IMPLEMENTS + OVERRIDE edges. Returns edge count created. */
int cbm_pipeline_implements_go(cbm_pipeline_ctx_t *ctx);

/* Edge type for an explicit base-class relation, keyed off the resolved
 * TARGET node's label: Interface → IMPLEMENTS, anything else → INHERITS.
 * The single decision point for BOTH the sequential semantic pass and the
 * parallel per-file resolve — the two venues must never diverge. */
const char *cbm_semantic_base_edge_type(const cbm_gbuf_node_t *base_node);

/* Explicit-language override detection on the full graph (serial tail).
 * For every IMPLEMENTS/INHERITS edge whose source is a non-Go class, matches
 * the class's DEFINES_METHOD children by name against the base's and creates
 * Method→Method OVERRIDE edges (Java @Override, TS/C#/Kotlin override, PHP
 * redefinition). Go is excluded: implicit satisfaction already covers it.
 * Returns edge count created. */
int cbm_pipeline_override_explicit(cbm_pipeline_ctx_t *ctx);

/* ── Git diff helpers (pass_gitdiff.c) ───────────────────────────── */

typedef struct {
    char status[CBM_SZ_4]; /* M/A/D/R */ /* "M", "A", "D", "R" */
    char path[CBM_SZ_512];
    char old_path[CBM_SZ_512]; /* non-empty only for renames */
} cbm_changed_file_t;

/* cbm_changed_hunk_t + cbm_parse_hunks moved to pipeline.h (public — consumed
 * by src/mcp/mcp.cpp's detect_changes for line-scoped seed detection). Visible
 * here via the `#include "pipeline/pipeline.h"` above. */

/* Parse git diff --name-status output. Returns count written to out. */
int cbm_parse_name_status(const char *output, cbm_changed_file_t *out, int max_out);

/* Parse "start,count" or "start" → (start, count). */
void cbm_parse_range(const char *s, int *out_start, int *out_count);

/* ── Config helpers (pass_configures.c) ──────────────────────────── */

/* Check if a string looks like an environment variable name
 * (uppercase + underscore + digits, at least 2 chars with uppercase). */
bool cbm_is_env_var_name(const char *s);

/* Normalize a config key: split camelCase/snake/dots, lowercase.
 * Writes normalized form to norm_out (underscore-joined).
 * Returns token count. tokens_out[] receives borrowed pointers into norm_out. */
int cbm_normalize_config_key(const char *key, char *norm_out, size_t norm_sz);

/* Check if a file path has a config file extension (.toml, .yaml, .env, etc.) */
/* Log a byte-level memory breakdown for `phase`: the graph buffer split by
 * what holds it, plus the retained per-file extraction results. Off unless
 * CBM_MEM_PROFILE is set to 1 — the walk is O(nodes + edges + files). `cache`
 * may be NULL when no extraction results are live. */
void cbm_pipeline_mem_profile(const char *phase, const cbm_gbuf_t *gbuf,
                              CBMFileResult *const *cache, int file_count);

bool cbm_has_config_extension(const char *path);

/* ── Enrichment helpers (pass_enrichment.c) ──────────────────────── */

/* Split camelCase string on lowercase→uppercase transitions.
 * Writes substrings to out[]. Returns count. Caller must free each out[i]. */
int cbm_split_camel_case(const char *s, char **out, int max_out);

/* Tokenize a decorator into lowercase words, filtering stopwords.
 * E.g. "@login_required" → ["login", "required"].
 * Writes words to out[]. Returns count. Caller must free each out[i]. */
int cbm_tokenize_decorator(const char *dec, char **out, int max_out);

/* ── Compile commands helpers (pass_compile_commands.c) ──────────── */

typedef struct {
    char **include_paths;
    int include_count;
    char **defines;
    int define_count;
    char standard[CBM_SZ_32];
} cbm_compile_flags_t;

/* Split a shell command string into arguments (handles quoting).
 * Writes args to out[]. Returns count. Caller must free each out[i]. */
int cbm_split_command(const char *cmd, char **out, int max_out);

/* Extract -I, -isystem, -D, -std= flags from compiler arguments.
 * Caller must free result with cbm_compile_flags_free(). */
cbm_compile_flags_t *cbm_extract_flags(const char **args, int argc, const char *directory);

/* Free a compile_flags_t allocated by cbm_extract_flags(). */
void cbm_compile_flags_free(cbm_compile_flags_t *f);

/* Parse compile_commands.json content. Returns map as parallel arrays.
 * out_paths[i] is the relative file path, out_flags[i] is its flags.
 * Returns count. Caller must free out_paths[i] and cbm_compile_flags_free(out_flags[i]). */
int cbm_parse_compile_commands(const char *json_data, const char *repo_path, char ***out_paths,
                               cbm_compile_flags_t ***out_flags);

/* Build a compile_commands.json flag index for repo_path (reads
 * <repo>/compile_commands.json). Returns NULL when absent/empty/unparseable. */
cbm_cc_index_t *cbm_cc_index_build(const char *repo_path);

/* Look up flags for a repo-relative path. Returns NULL when not found. */
const cbm_compile_flags_t *cbm_cc_index_lookup(const cbm_cc_index_t *idx, const char *rel_path);

/* Free a cc index and all owned flags. */
void cbm_cc_index_free(cbm_cc_index_t *idx);

/* NULL-terminated define / include-path arrays for a repo-relative file
 * (NULL when the file has no compile_commands entry). */
const char **cbm_cc_index_defines(const cbm_cc_index_t *idx, const char *rel_path);
const char **cbm_cc_index_includes(const cbm_cc_index_t *idx, const char *rel_path);

/* ── Infrascan helpers (pass_infrascan.c) ─────────────────────────── */

/* File identification helpers */
bool cbm_is_dockerfile(const char *name);
bool cbm_is_compose_file(const char *name);
bool cbm_is_cloudbuild_file(const char *name);
bool cbm_is_env_file(const char *name);
bool cbm_is_shell_script(const char *name, const char *ext);
bool cbm_is_kustomize_file(const char *name);
bool cbm_is_k8s_manifest(const char *name, const char *content);

/* Secret detection */
bool cbm_is_secret_binding(const char *key, const char *value);
bool cbm_is_secret_value(const char *value);

/* Clean JSON array brackets from CMD/ENTRYPOINT values.
 * E.g. ["./app", "--flag"] → ./app --flag
 * Writes result to out (up to out_sz). */
void cbm_clean_json_brackets(const char *s, char *out, size_t out_sz);

/* Key-value pair for environment variables / config entries */
typedef struct {
    char key[CBM_SZ_128];
    char value[CBM_SZ_512];
} cbm_env_kv_t;

/* Dockerfile parsing result */
typedef struct {
    char base_image[CBM_SZ_256];
    char stage_images[CBM_SZ_16][CBM_SZ_256];
    char stage_names[CBM_SZ_16][CBM_SZ_128];
    int stage_count;
    char exposed_ports[CBM_SZ_16][CBM_SZ_32];
    int port_count;
    cbm_env_kv_t env_vars[CBM_SZ_64];
    int env_count;
    char build_args[CBM_SZ_32][CBM_SZ_128];
    int build_arg_count;
    char workdir[CBM_SZ_256];
    char cmd[CBM_SZ_512];
    char entrypoint[CBM_SZ_512];
    char healthcheck[CBM_SZ_512];
    char user[CBM_SZ_64];
} cbm_dockerfile_result_t;

/* Dotenv parsing result */
typedef struct {
    cbm_env_kv_t env_vars[CBM_SZ_64];
    int env_count;
} cbm_dotenv_result_t;

/* Shell script parsing result */
typedef struct {
    char shebang[CBM_SZ_256];
    cbm_env_kv_t env_vars[CBM_SZ_64];
    int env_count;
    char sources[CBM_SZ_16][CBM_SZ_256];
    int source_count;
    char docker_cmds[CBM_SZ_16][CBM_SZ_256];
    int docker_cmd_count;
} cbm_shell_result_t;

/* Terraform variable */
typedef struct {
    char name[CBM_SZ_128];
    char type[CBM_SZ_64];
    char default_val[CBM_SZ_256];
    char description[CBM_SZ_256];
} cbm_tf_variable_t;

/* Terraform resource / data source */
typedef struct {
    char type[CBM_SZ_128];
    char name[CBM_SZ_128];
} cbm_tf_resource_t;

/* Terraform module */
typedef struct {
    char tf_name[CBM_SZ_128];
    char source[CBM_SZ_256];
} cbm_tf_module_t;

/* Terraform parsing result */
typedef struct {
    cbm_tf_resource_t resources[CBM_SZ_32];
    int resource_count;
    cbm_tf_variable_t variables[CBM_SZ_32];
    int variable_count;
    char outputs[CBM_SZ_32][CBM_SZ_128];
    int output_count;
    char providers[CBM_SZ_16][CBM_SZ_128];
    int provider_count;
    cbm_tf_module_t modules[CBM_SZ_16];
    int module_count;
    cbm_tf_resource_t data_sources[CBM_SZ_16];
    int data_source_count;
    char backend[CBM_SZ_128];
    bool has_locals;
} cbm_terraform_result_t;

/* Parse a Dockerfile from source text. Returns 0 if parsed, -1 if empty/invalid. */
int cbm_parse_dockerfile_source(const char *source, cbm_dockerfile_result_t *out);

/* Parse a .env file from source text. Returns 0 if parsed, -1 if empty. */
int cbm_parse_dotenv_source(const char *source, cbm_dotenv_result_t *out);

/* Parse a shell script from source text. Returns 0 if parsed, -1 if empty. */
int cbm_parse_shell_source(const char *source, cbm_shell_result_t *out);

/* Parse a Terraform file from source text. Returns 0 if parsed, -1 if empty. */
int cbm_parse_terraform_source(const char *source, cbm_terraform_result_t *out);

/* Helm Chart.yaml parse result: chart name + dependency chart names (#338). */
enum { CBM_HELM_MAX_DEPS = 128, CBM_HELM_NAME_MAX = 128 };
typedef struct {
    char chart_name[CBM_HELM_NAME_MAX];
    char deps[CBM_HELM_MAX_DEPS][CBM_HELM_NAME_MAX];
    int dep_count;
} cbm_helm_chart_t;

/* Parse a Helm Chart.yaml: top-level `name:` and `dependencies:` list names.
 * Returns 0 if parsed (name or deps found), -1 otherwise. */
int cbm_parse_helm_chart(const char *source, cbm_helm_chart_t *out);

/* Build an infrastructure QN. Caller must free the returned string. */
char *cbm_infra_qn(const char *project_name, const char *rel_path, const char *infra_type,
                   const char *service_name);

/* ── Parallel pipeline prototypes (pass_parallel.c) ─────────────── */

/* Phase 3A: Parallel extract + create definition nodes.
 * Each worker creates nodes in a per-worker gbuf, then merges into ctx->gbuf.
 * Caches CBMFileResult* in result_cache[file_idx] for reuse in Phase 3B/4.
 * shared_ids provides globally unique node/edge IDs across workers. */

/* Source-retention tuning for cbm_parallel_extract_ex. Zero-valued byte caps
 * mean "use the derived default" (RAM-fraction total, clamped to an absolute
 * ceiling; modest per-file cap); CBM_RETAIN_TOTAL_MB / CBM_RETAIN_PER_FILE_MB
 * override those. retain_sources_set=false keeps the default retain policy. */
typedef struct {
    bool retain_sources;
    bool retain_sources_set; /* false keeps the default retain_sources policy */
    size_t retain_total_budget_bytes;
    size_t retain_per_file_max_bytes;
} cbm_parallel_extract_opts_t;

int cbm_parallel_extract_ex(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                            CBMFileResult **result_cache, cbm_atomic_int64 *shared_ids,
                            int worker_count, const cbm_parallel_extract_opts_t *opts);
int cbm_parallel_extract(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                         CBMFileResult **result_cache, cbm_atomic_int64 *shared_ids,
                         int worker_count);

/* Phase 3B: Serial registry build from cached extraction results.
 * Creates DEFINES, DEFINES_METHOD, and IMPORTS edges in ctx->gbuf.
 * Registers callable symbols (Function/Method/Class) in ctx->registry. */
int cbm_build_registry_from_cache(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count, CBMFileResult **result_cache);

/* Phase 4: Parallel call/usage/semantic resolution.
 * Each worker resolves calls, usages, throws, rw, inherits, decorates,
 * and implements edges into per-worker edge bufs, then merges.
 * Runs Go-style implicit IMPLEMENTS as serial post-step. */
/* Opaque module-def index — defined in pass_lsp_cross.c. Forward-declared
 * here so we can include it in cbm_parallel_resolve's signature without
 * pulling the pass header into every consumer of pipeline_internal.h. */
struct CBMModuleDefIndex;

/* cbm_parallel_resolve's cross_registries param is typed `void*` to avoid
 * pulling lsp/go_lsp.h into every TU that includes pipeline_internal.h.
 * Callers cast a CBMCrossLspRegistries* (defined in pass_lsp_cross.h). */

int cbm_parallel_resolve(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                         CBMFileResult **result_cache, cbm_atomic_int64 *shared_ids,
                         int worker_count,
                         /* Cross-file LSP inputs — pre-built once by the caller and
                          * shared read-only across workers (typed non-const to match
                          * the existing cbm_run_X_lsp_cross signatures the resolve
                          * worker forwards them to). Pass NULL/0/NULL to skip. */
                         CBMLSPDef *all_defs, int def_count, char *const *def_modules,
                         /* Optional inverted index module_qn → defs[] — fallback
                          * path when there's no pre-built registry for this lang. */
                         struct CBMModuleDefIndex *module_def_index,
                         /* Optional Tier 2 full: pre-built per-language registries.
                          * For each language with a non-NULL entry, workers use the
                          * cbm_run_X_lsp_cross_with_registry fast path (skip per-
                          * file registry build entirely). Falls back to the filter
                          * + per-file build path when entry is NULL or struct is NULL.
                          * Typed as void* here to dodge the typedef/tag ordering
                          * problem — pass_parallel.c casts back to CBMCrossLspRegistries*. */
                         void *cross_registries);

/* Post-merge: create Route nodes for HTTP_CALLS/ASYNC_CALLS edges that
 * have url_path in properties but point to library functions instead of routes.
 * Re-targets these edges to Route nodes for cross-service traversal. */
void cbm_pipeline_create_route_nodes(cbm_gbuf_t *gb);

/* True for an edge cbm_pipeline_create_route_nodes derives from the rest of
 * the graph and no file writes: every DATA_FLOWS, and the HANDLES of the
 * infra match, the prefix bridge, gRPC services and SvelteKit files. An
 * incremental update drops these and runs the pass again. */
bool cbm_pipeline_route_edge_is_derived(const cbm_gbuf_edge_t *edge);

/* Above this many project files the parallel resolve runs. A full index and an
 * update of the same project take the same route: the two resolve names from
 * different evidence, so an edited file took other USAGE, WRITES and INHERITS
 * targets from the sequential passes than its full index had. */
enum { CBM_PIPELINE_MIN_FILES_FOR_PARALLEL = 50 };

/* Create the File node of every listed file with its Folder chain and the
 * CONTAINS_FOLDER / CONTAINS_FILE edges; what exists already stays. `root_qn`
 * is the node that holds the top-level entries (Branch, else Project). */
void cbm_pipeline_structure_files(cbm_gbuf_t *gbuf, const char *project, const char *root_qn,
                                  const cbm_stem_marks_t *marks, const cbm_file_info_t *files,
                                  int file_count);

/* Route nodes and INFRA_MAPS edges the config files' extraction results
 * declare (topic/queue bindings, exposed endpoint URLs). */
void cbm_pipeline_infra_routes(cbm_gbuf_t *gbuf, const cbm_file_info_t *files,
                               CBMFileResult **result_cache, int file_count);

/* A client interface method's declared request (Retrofit @GET("v1/x"),
 * CBMDefinition.client_route_path): an HTTP_CALLS edge from func_id to the
 * __route__<METHOD>__<path> Route. Emitted at definition time by both
 * definition passes and re-run by the route pass (pass_route_nodes.cpp). */
void cbm_pipeline_emit_client_route_call(cbm_gbuf_t *gb, int64_t func_id, const char *path,
                                         const char *method);

/* ── Pass function prototypes ────────────────────────────────────── */

int cbm_pipeline_pass_definitions(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count);
/* Enter a definition in the name registry, as a full index does. False when its
 * label has no place there. */
bool cbm_pipeline_register_def(cbm_registry_t *registry, const CBMDefinition *def, const char *rel,
                               CBMLanguage lang, size_t module_prefix_len);
/* The extraction of that pass alone, on this thread; see results_ready. */
void cbm_pipeline_extract_files(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                int file_count, CBMFileResult **cache);

int cbm_pipeline_pass_k8s(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count);

int cbm_pipeline_pass_calls(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count);

/* Cross-file LSP type-aware call resolution pass. Augments per-file
 * resolved_calls with cross-file resolutions before call edges are emitted.
 * Implementation: src/pipeline/pass_lsp_cross.c. */
/* Files marked in `context_only` (NULL = none) give their definitions and are
 * not resolved themselves. The caller releases what the results borrow with
 * cbm_pipeline_release_seq_cross once the calls pass is done. */
int cbm_pipeline_pass_lsp_cross(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                int file_count, CBMFileResult **cache, const bool *context_only);
void cbm_pipeline_release_seq_cross(cbm_pipeline_ctx_t *ctx);

/* Sub-passes called from pass_calls: pattern-based edge extraction */
void cbm_pipeline_pass_fastapi_depends(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                       int file_count);

int cbm_pipeline_pass_usages(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count);

int cbm_pipeline_pass_semantic(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                               int file_count);

int cbm_pipeline_pass_tests(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count);

int cbm_pipeline_pass_githistory(cbm_pipeline_ctx_t *ctx);

/* Pre-computed git history result for fused post-pass parallelism. */
typedef struct {
    cbm_change_coupling_t *couplings;
    int count;
    int commit_count;
    /* Per-file temporal data (change_count + last_modified) for File nodes.
     * NULL when the history pass had no commits to analyse. */
    cbm_file_temporal_t *file_temporal;
    int file_temporal_count;
} cbm_githistory_result_t;

/* Compute change couplings without touching the graph buffer.
 * Can run on a separate thread while other passes use the gbuf. */
int cbm_pipeline_githistory_compute(const char *repo_path, cbm_githistory_result_t *result);

/* Apply pre-computed couplings to the graph buffer (main thread only). */
int cbm_pipeline_githistory_apply(cbm_pipeline_ctx_t *ctx, const cbm_githistory_result_t *result);

/* Pre-dump pass: decorator tags enrichment (operates on gbuf). */
int cbm_pipeline_pass_decorator_tags(cbm_gbuf_t *gbuf, const char *project);

/* Pre-dump pass: config ↔ code linking. */
int cbm_pipeline_pass_configlink(cbm_pipeline_ctx_t *ctx);

/* Pre-dump pass: SIMILAR_TO edges via MinHash fingerprinting. */
int cbm_pipeline_pass_similarity(cbm_pipeline_ctx_t *ctx);

/* Pre-dump pass: SEMANTICALLY_RELATED edges via algorithmic embeddings.
 * Opt-in: only runs when CBM_SEMANTIC_ENABLED=1. */
int cbm_pipeline_pass_semantic_edges(cbm_pipeline_ctx_t *ctx);

/* Pre-dump pass: interprocedural complexity propagation (Tier B).
 * Propagates per-function loop_depth along CALLS edges into a transitive
 * worst-case nested-loop estimate (transitive_loop_depth) and flags call-graph
 * cycles (recursive). Runs on the graph buffer before the dump. */
void cbm_pipeline_pass_complexity(cbm_pipeline_ctx_t *ctx);

/* Pre-dump pass: per-symbol importance score (weighted degree), in
 * pass_complexity.cpp.
 *   importance = sqrt(num_refs) * priv * generic * distinct * test_penalty
 * Stored as a numeric "importance" key inside the node's EXISTING
 * properties_json — no schema change and no index-format bump; indexes written
 * by older builds simply lack the key and consumers must tolerate its absence.
 * MUST run over the COMPLETE graph: after pass_tests, after CALLS/USAGE
 * extraction, and — on the incremental route — after the inbound cross-file
 * edges of re-extracted files have been re-linked. Scored earlier, a symbol's
 * callers in unchanged files are invisible and its score persists as 0. */
void cbm_pipeline_pass_importance(cbm_pipeline_ctx_t *ctx);

/* Write the numeric "importance" key into a node's properties JSON object.
 * IDEMPOTENT: an existing key is overwritten in place, never appended twice —
 * the incremental path re-scores nodes rehydrated from the store that already
 * carry the key. A blob that is not a JSON object is left untouched. */
void cbm_pipeline_importance_append_prop(cbm_gbuf_node_t *node, double score);

/* Work counter: same-name-group member visits made by distinct-file counting
 * (monotonic; callers diff before/after). Goes superlinear if the
 * per-distinct-name memoization is ever lost. */
uint64_t cbm_pipeline_importance_name_visits(void);

/* ── Env URL scanner (pass_envscan.c) ────────────────────────────── */

typedef struct {
    char key[CBM_SZ_128];
    char value[CBM_SZ_512];
    char file_path[CBM_SZ_256];
} cbm_env_binding_t;

/* Scan a project directory for environment variable assignments with URL values.
 * Walks the filesystem, scans Dockerfiles, shell scripts, .env, YAML, TOML,
 * Terraform, and .properties files. Filters out secrets.
 * Returns number of bindings written to out (up to max_out).
 * NOTE: this walker currently has no production callers — it is exercised
 * only by tests. The _excluded variant honors discovery exclusions for
 * consistency with the pkgmap/path-alias walks (#792); the plain variant
 * scans unexcluded (NULL exclusion list). */
int cbm_scan_project_env_urls(const char *root_path, cbm_env_binding_t *out, int max_out);
int cbm_scan_project_env_urls_excluded(const char *root_path, cbm_env_binding_t *out, int max_out,
                                       char **excluded_dirs, int excluded_count);

/* ── Incremental pipeline (pipeline_incremental.c) ───────────────── */

/* Run incremental re-index on an existing disk DB.
 * Classifies files by mtime+size, deletes changed nodes, re-parses changed
 * files, merges into disk DB. Returns 0 on success. */
/* Returned when the database lacks the stored definitions of an unchanged file
 * (file_defs.h), or when the change reaches so many files that a full index
 * costs less. Nothing was written; the caller takes the full route. */
enum { CBM_INCREMENTAL_NEEDS_FULL = 1 };
int cbm_pipeline_run_incremental(cbm_pipeline_t *p, const char *db_path, cbm_file_info_t *files,
                                 int file_count);

/* Sync the main buffer's id counter after a parallel extract or resolve.
 * Merged worker nodes keep their shared ids, and merged edges take fresh ids
 * from the main counter after the highest of them, so the main counter can
 * end above the shared one: the sync only ever raises it. */
void cbm_pipeline_sync_next_id(cbm_gbuf_t *gb, cbm_atomic_int64 *shared_ids);

#ifdef CBM_ENABLE_TEST_SEAMS
/* Runs on the syncing thread right before each cbm_pipeline_sync_next_id. */
void cbm_pipeline_set_id_sync_hook_for_tests(void (*hook)(cbm_gbuf_t *, void *), void *ctx);
/* Sees the complete graph buffer just before the full route dumps it (the
 * dump releases the buffer's indexes). Thread-local, like the sync hook. */
void cbm_pipeline_set_before_dump_hook_for_tests(void (*hook)(const cbm_gbuf_t *, void *),
                                                 void *ctx);
#endif

#ifdef CBM_ENABLE_TEST_SEAMS
/* Session-brief carry-over bound (PL_BRIEF_RECOMPUTE_MAX_NODES); <= 0 resets. */
void cbm_pipeline_test_set_brief_recompute_max(int64_t nodes);
/* One-shot callback after classification, for concurrent source-edit tests. */
void cbm_pipeline_test_after_classify(void (*callback)(void *), void *data);
void cbm_pipeline_test_after_extract(void (*callback)(void *), void *data);
/* While set, every branch stamp write fails (as a busy or read-only cache
 * would make it). */
void cbm_pipeline_test_fail_stamp(bool fail);
#endif

/* Write this checkout's branch onto the Branch node of the database at
 * db_path when it names another (pipeline.cpp). 1 wrote, 0 nothing to
 * write, -1 a write was needed and failed. */
int cbm_pipeline_stamp_branch(cbm_pipeline_t *p, const char *db_path);
/* The same on a store the caller has open read-write (NULL: -1), with the
 * same returns. */
int cbm_pipeline_stamp_branch_store(cbm_pipeline_t *p, cbm_store_t *s);

/* Pipeline accessors for incremental use */
const char *cbm_pipeline_repo_path(const cbm_pipeline_t *p);
atomic_int *cbm_pipeline_cancelled_ptr(cbm_pipeline_t *p);
/* Record committed graph size (#334 gate axis) from the incremental path,
 * which cannot see the opaque cbm_pipeline struct. Call before the dump. */
void cbm_pipeline_set_committed_counts(cbm_pipeline_t *p, int nodes, int edges);
/* Forget the file errors recorded after the first `count`: the run that found
 * them gives way to a full one, which finds them again. */
void cbm_pipeline_trim_file_errors(cbm_pipeline_t *p, int count);
/* Record how many source files this run re-extracted (incremental path). */
void cbm_pipeline_set_files_reparsed(cbm_pipeline_t *p, int count);
/* True when this run's database was recorded for another checkout, so the
 * incremental pass hashes same-size files even when their mtime matches. */
bool cbm_pipeline_verify_content(const cbm_pipeline_t *p);
/* Whether the live database changed after the run's last artifact export
 * (cbm_pipeline_run exports at the end iff so). */
void cbm_pipeline_set_artifact_stale(cbm_pipeline_t *p, bool stale);

/* Parse a gRPC stub call "<service-stub>.<method>" into the canonical proto
 * service name + method. Returns true ONLY when a recognized gRPC stub/client
 * suffix is present (the stub-type signal that gates Route emission, #294).
 * Exposed for testing. */
bool extract_grpc_service_method(const char *callee, char *service, size_t srv_sz, char *method,
                                 size_t meth_sz);

/* Emit the GRPC_CALLS, GRAPHQL_CALLS or TRPC_CALLS edge of a call the service
 * patterns put in `svc`; CBM_SVC_NONE is gRPC too when the resolved name holds
 * a generated client type. False: no edge, the call is still the caller's to
 * emit (none of the three, or gRPC code that is no client method, like the
 * constructor NewCartServiceClient). `refused_guess`: a guard refused the
 * resolution, so only the text of the call may name the service. Both call
 * passes ask here (pass_parallel.cpp; upstream bb6a5ce1). */
bool cbm_pipeline_emit_rpc_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                                const CBMCall *call, const cbm_resolution_t *res,
                                cbm_svc_kind_t svc, bool refused_guess);

/* Extraction back-pressure observability (pass_parallel.c): nap-cycle counter
 * for the over-budget collect+nap gate. Test hook — asserts the gate stops
 * re-paying the nap tax once a full cycle failed to reclaim under budget
 * (futile: the resident floor, not transients, holds the memory). */
long cbm_pp_bp_nap_cycles(void);
void cbm_pp_bp_nap_cycles_reset(void);

/* The walk-coverage entry for one extracted file (upstream 8c1a9d61). Phase
 * "walk_truncated" (reason "<visited>/<total> nodes walked") when the unified
 * walk stopped at its budget; phase "lsp_skipped" (reason "<rule>, <total>
 * nodes") when the file was indexed without its per-file and cross-file LSP
 * walks. Both files WERE indexed — this is coverage, not a skip. Returns NULL
 * when the walks covered the whole file. Shared by the sequential and parallel
 * extract loops so the two cannot drift. */
const char *cbm_walk_coverage_entry(const CBMFileResult *r, char *reason, size_t reason_sz);

/* Finish a call edge's props: `props` is a CBM_SZ_2K buffer holding `n` bytes
 * of an unclosed JSON object. Appends the call's ,"args":[...] (and, when
 * `with_line`, its ,"line":N), then the closing brace. Returns false (props
 * unusable, store "{}" instead) when the blob did not fit. The one formatter
 * behind both passes' HTTP_CALLS / ASYNC_CALLS props (pass_parallel.cpp,
 * upstream a7016270). */
bool cbm_pipeline_close_call_props(char *props, int n, const CBMCall *call, bool with_line);

/* Go 1.22 ServeMux registrations may name a method and a host before the path
 * ("POST /v1/x", "GET api.example.com/v1/x", upstream #2537). For a Go
 * `Handle` / `HandleFunc` call, the path inside its first argument; NULL for
 * any other language or callee (`store.Get("users/123")`), for a URL argument,
 * and for an argument that is no such pattern (a plain "/v1/x" included). The
 * one reader of that grammar behind both passes (pass_parallel.cpp). */
const char *cbm_pipeline_mux_route_path(const CBMCall *call, CBMLanguage lang);

/* The method of a route registration's Route: the verb its callee names
 * (`router.GET`), else the method its Go ServeMux pattern names
 * (`mux.HandleFunc("POST /v1/x", h)`), else the callee's own answer (ANY or
 * NULL). `buf` (CBM_SZ_16) holds a pattern method. Shared by both passes so
 * their Routes stay byte-identical (pass_parallel.cpp). */
const char *cbm_pipeline_route_reg_method(const CBMCall *call, CBMLanguage lang, char *buf,
                                          size_t buf_sz);

#ifdef __cplusplus
}
#endif
#endif /* CBM_PIPELINE_INTERNAL_H */
