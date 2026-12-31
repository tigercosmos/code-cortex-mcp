#ifndef CBM_HELPERS_H
#define CBM_HELPERS_H

#include "cbm.h"

// Extract text of a node from source. Returns arena-allocated string.

#ifdef __cplusplus
extern "C" {
#endif

const char *cbm_overload_at(const CBMFileResult *result, uint32_t offset);
const char *cbm_overload_qn(CBMArena *arena, const char *family, uint32_t offset);
const char *cbm_overload_family(CBMArena *arena, const char *qualified_name);

// Portable memmem: find first occurrence of `needle` (needle_len bytes) within
// `haystack` (haystack_len bytes). Returns a pointer into haystack, or NULL.
// Hand-rolled so it compiles identically on all platforms (GNU/BSD-only
// memmem is unavailable under msys2-clang on Windows).
void *cbm_memmem(const void *haystack, size_t haystack_len, const void *needle, size_t needle_len);

char *cbm_node_text(CBMArena *a, TSNode node, const char *source);

// Check if a string is a language keyword (should be skipped as callee/usage).
bool cbm_is_keyword(const char *name, CBMLanguage lang);

// Check if a name is a builtin we mint a real graph node for, so a CALL to it
// must NOT be keyword-filtered out of call extraction (the LSP resolves it to
// the injected builtin node and forms a CALLS edge). Narrower than
// cbm_is_keyword: it only covers builtins with a target node, so un-filtering
// them cannot produce a node-less / Module-sourced edge. The Python set MUST
// stay in sync with kPyBuiltinNodes in internal/cbm/lsp/py_builtins.c.
bool cbm_is_resolvable_builtin(const char *name, CBMLanguage lang);

// Classify a string literal as URL, config, or neither.
// Returns CBM_STRREF_URL (0), CBM_STRREF_CONFIG (1), or -1 for neither.
int cbm_classify_string(const char *str, int len);

// Check if a name is exported per language convention.
bool cbm_is_exported(const char *name, CBMLanguage lang);

// The one rule for "is this path test code": a test directory on the path, or
// the test file-name convention of the file's extension. Everything that asks
// by path shares it: extraction's is_test flag, TESTS edges, importance,
// trace_path's include_tests, inspect_symbol, semantic_query's order and
// get_architecture's routes. NULL and "" are not tests.
bool cbm_is_test_path(const char *path);

// cbm_is_test_path plus what only the detected language can decide (MATLAB's
// Test*.m).
bool cbm_is_test_file(const char *rel_path, CBMLanguage lang);

// Find the innermost enclosing function node by walking parent chain.
// Returns a null node if none found.
TSNode cbm_find_enclosing_func(TSNode node, CBMLanguage lang);

// Get the QN of an enclosing function, or module_qn if none. A GoogleTest
// macro head is named as the def walk names it (cbm_cpp_test_macro_name).
// pp_test_spans: the preprocessed view's map to the raw tests
// (cbm_test_span_owner_qn), NULL in a raw view.
const char *cbm_enclosing_func_qn(CBMArena *a, TSNode node, CBMLanguage lang, const char *source,
                                  const char *project, const char *rel_path, const char *module_qn,
                                  const CBMTestSpanMap *pp_test_spans, CBMExtractCtx *ctx);

// Cached version: uses ctx->ef_cache to avoid repeated parent-chain walks.
const char *cbm_enclosing_func_qn_cached(CBMExtractCtx *ctx, TSNode node);

// Max declarator-chain descent depth for C/C++/CUDA/GLSL function-name
// resolution. Single source of truth — extract_defs.c's DECLARATOR_DEPTH_LIMIT
// is derived from this so the three extractors cannot drift.
#define CBM_DECLARATOR_DEPTH_LIMIT 8

// Resolve the function-name node for a C/C++/CUDA/GLSL `function_definition`.
// Such nodes have no `name` field — the name is nested in the declarator chain
// (pointer/function/parenthesized/array declarators wrap it; out-of-line method
// definitions name it with a qualified_identifier). Descends the `declarator`
// field to the innermost name node and returns it, or a null node if none is
// found. Shared by the defs, calls, and unified extractors so all three agree on
// enclosing-function attribution — drift between private copies caused #438.
TSNode cbm_resolve_c_declarator_name_node(TSNode func_node);

/* An out-of-line definition the parse left inside a class body (see
 * cbm_class_body_end): `void K::f(...) {` reads there as a bit-field `K`
 * followed by an ERROR that holds `f(...)`. True for such a node, with
 * *qualifier the node of K and *name that of f (may be null). K names no
 * function; the expanded parse gives the definition. */
bool cbm_c_misread_qualified_head(TSNode func_node, TSNode *qualifier, TSNode *name);

// tree-sitter error recovery around an unknown leading macro: `API RetT name(...)`
// (`XXH_PUBLIC_API XXH64_hash_t XXH64(...)`, `JEMALLOC_ALWAYS_INLINE T *f(...)`)
// carries one identifier more than the declaration grammar admits, so the parser
// recovers in one of two shapes, and neither names the function:
//   - C++ inserts a zero-width MISSING "::" and reads `RetT name` as the
//     out-of-line name `RetT::name`; with a pointer return, the name side is a
//     pointer_type_declarator that wraps the function_declarator;
//   - C and C++ keep RetT as the declarator identifier and put the real name in
//     an ERROR node directly before the parameter list.
// cbm_c_qualifier_is_recovered: true when `qid` (a qualified_identifier or
// scoped_identifier) is the first shape, i.e. its "::" token is MISSING.
// cbm_c_recovered_func_name: the real name node of the second shape for a
// function_declarator, or a null node when the declarator is not that shape.
// Shared by every C-family declarator walk (defs, call scope, params, C LSP) so
// the def QN and every caller QN agree on the recovered name.
bool cbm_c_qualifier_is_recovered(TSNode qid);
TSNode cbm_c_recovered_func_name(TSNode func_declarator);

// True for a C keyword that error recovery can surface as a function "name"
// (`else if (a) (b) {` split by #ifdef reads as a definition named `if`).
// cbm_func_name_node_text returns NULL for these in the C-declarator grammars,
// so neither a def nor a call scope is minted; the C LSP applies the same test.
bool cbm_c_reserved_func_name(const char *name);

// True for the languages whose `#define`s become Macro nodes: C, C++, CUDA,
// GLSL, Objective-C and ISPC. The one predicate for what follows from the C
// preprocessor: the `#macro` QN namespace (CBM_MACRO_QN_SUFFIX) and the
// `variants` property (CBMDefinition.variants), because #if branches are what
// lets one of these files define a name more than once.
bool cbm_is_c_preprocessor_lang(CBMLanguage lang);

// Macro-wrapped definition name (#946): `void FNAME(first)(void)` and
// `void Cls::__API_HOOK(Spawn)()` parse as a function_declarator whose own
// declarator is ANOTHER function_declarator — the macro call. Valid C/C++ never
// nests them directly (a function cannot return a function; a function-pointer
// return has a parenthesized_declarator in between), so the shape is always a
// function-like macro spelling the name. When `decl` is such an outer
// function_declarator and the macro takes exactly one bare name, returns that
// name node ("first", "Spawn"); otherwise a null node, and callers keep their
// ordinary declarator walk. Shared by the declarator resolver and the C LSP so
// the def name and the LSP caller QN agree.
TSNode cbm_c_macro_wrapped_name_node(TSNode decl);

// Convert a resolved function/method name node to its name string, normalizing a
// C++ conversion-operator's `operator_cast` node (which spans the full
// "operator bool() const") down to "operator bool". Shared by the defs and
// unified extractors so the def name and call-scope QN agree.
// Also strips the surrounding quotes from a Nix quoted attrpath segment, so
// `"kebab-case" = a: a;` is named kebab-case rather than "kebab-case". Takes the
// language for that reason; every caller must pass ctx->language.
char *cbm_func_name_node_text(CBMArena *a, TSNode name_node, const char *source, CBMLanguage lang);

// Haskell: an infix-form operator definition (`a <+> b = …`) resolves to a bare
// `operator` node; returns `(<+>)`, the name the prefix form already gets.
// Returns `text` unchanged for any other node. Shared by the defs and unified
// extractors so the def name and call-scope QN agree (#2440).
char *cbm_haskell_operator_def_name(CBMArena *a, TSNode name_node, char *text);

// ── Nix attrpath helpers ──
// A Nix binding's name is a PATH (`a.b.c = …`) whose segments may be quoted or
// interpolated. Shared by the defs and unified (call-scope) extractors so both
// derive the same name and the same scope prefix — divergence makes a CALLS edge
// name a source node that does not exist, and it is dropped at write.

// Strip one matching pair of surrounding double quotes, in place.
void cbm_nix_strip_attr_quotes(char *text);

// True when an attrpath segment contains a `${...}` interpolation and therefore
// has no statically knowable name.
bool cbm_nix_attr_is_interpolated(TSNode attr);

// The leaf segment of an attrpath — the name. Null node for an empty attrpath.
TSNode cbm_nix_attrpath_last_attr(TSNode attrpath);

// The scope prefix of an attrpath: all segments but the leaf, quote-stripped and
// dot-joined, so `a.b.fn = …` qualifies identically to `a = { b = { fn = …; }; }`.
// NULL for a single-segment path, or when a leading segment is interpolated.
const char *cbm_nix_attrpath_scope(CBMArena *a, TSNode attrpath, const char *source);

// True when a Nix `binding`'s value is an attribute set — the binding names a
// scope rather than defining a value. Excludes let-bindings and lambda values.
bool cbm_nix_binding_is_attrset_scope(TSNode node);

// The scope QN contributed by a Nix `binding` whose value is an attribute set.
// Called by BOTH extract_defs.cpp and extract_unified.cpp, which carry separate
// compute_class_qn implementations — sharing this makes a def/call-scope QN
// mismatch (which silently drops the CALLS edge) structurally impossible.
const char *cbm_nix_binding_scope_qn(CBMExtractCtx *ctx, TSNode node, const char *saved_enclosing);

// The QN-relative name of a Nix binding — its attrpath scope joined to `name`.
// Callers prepend the enclosing attrset scope (or the module QN), so a dotted
// attrpath and an enclosing attrset compose into one qualified name.
const char *cbm_nix_qn_name(CBMArena *a, TSNode func_node, const char *source, const char *name);

// ── Elixir def-head guards ──
// `def f(x) when g` parses its WHOLE head as a `when` binary_operator, so the
// `f(x)` call naming the function is the operator's left operand, and more than
// one guard (`when a when b`) nests those operators right-associatively. The
// defs walk and the channels walk read that same first argument, so they share
// these helpers. cbm_elixir_is_when_guard answers "is this node a guarded
// head"; the unwrap returns the head under every guard, or the node unchanged;
// cbm_elixir_def_head_is answers whether a node is that head or one of the
// guard operators above it. All three test the operator token, so an operator
// definition (`def a + b`) is left alone rather than mis-read as a guard.
bool cbm_elixir_is_when_guard(TSNode node);
TSNode cbm_elixir_def_head_unwrap_guard(TSNode first_arg);
bool cbm_elixir_def_head_is(TSNode signature, TSNode node);

// Resolve a function/method definition node's NAME node across all ~130 grammars
// (generic `name` field, arrow→declarator, C/C++ declarator chain, plus the many
// per-language quirks: Fortran subroutine, SCSS mixin, SQL create_function, R,
// PowerShell, Ada, the Lisp/FP family, etc.). Defined in extract_defs.c. Shared by
// the defs, calls, and unified extractors so all three agree on enclosing-function
// naming — drift between private copies caused the Module-mis-attribution of
// gap #3 (and #438 for the C-declarator case).
TSNode cbm_resolve_func_name(TSNode node, CBMLanguage lang);

// For an out-of-line C++/CUDA definition (`void Foo::bar() {...}`), the scope
// path of the qualified declarator ("Foo", "ns.Outer.Inner", "ns"), or NULL for
// an unqualified one; *names_class: its last segment is a class, not a
// namespace. Defined in extract_defs.cpp. Shared so the unified (call-scope)
// extractor computes the SAME enclosing QN as the def extractor: drift dropped
// the class qualifier from in-body calls (#554/#621).
char *cbm_cpp_out_of_line_scope(CBMExtractCtx *ctx, TSNode node, bool *names_class);

/* `name` under the class or namespace `enclosing_qn`, or under the file's
 * module when that is NULL. */
const char *cbm_scoped_fqn(CBMExtractCtx *ctx, const char *enclosing_qn, const char *name);

/* The qualifier a C++/CUDA function definition is declared with, joined by '.'
 * ("Foo", "ns.Foo"), namespaces included; NULL when the name is unqualified.
 * Vec<T>::push names the class template Vec; a specialization keeps its
 * arguments (Vec<int>). */
char *cbm_cpp_declarator_scope_path(CBMArena *a, TSNode node, const char *source);

/* `path` as QNs spell it: a namespace alias of the file replaced by its target,
 * an inline namespace left out (so the result can be empty). */
char *cbm_cpp_plain_scope_path(CBMArena *a, const CBMNamespaceMap *map, char *path);

/* The namespaces of the file (CBMExtractCtx.cpp_namespaces), read on the first
 * call. NULL in other languages and on allocation failure. */
const CBMNamespaceMap *cbm_cpp_namespaces(CBMExtractCtx *ctx);
/* C++/CUDA: the namespace QN ("<module>.a.b") a definition at `node` outside
 * every class goes under, NULL for none and in other languages (upstream
 * e1bf7cc6). */
const char *cbm_cpp_namespace_qn(CBMExtractCtx *ctx, TSNode node);

/* Go: resolve a method_declaration's receiver parameter_list down to the bare
 * receiver type_identifier (unwrapping pointer_type / generic_type). Shared by
 * def extraction (extract_defs.cpp), call-scope attribution
 * (extract_unified.cpp) and the Go LSP caller QN (go_lsp.cpp) so the
 * receiver-qualified method QN has ONE formula. */
char *cbm_go_receiver_type_name(CBMArena *a, TSNode recv, const char *source);

/* C#: true for a C# 14 extension block, which the grammar parses as a
 * constructor_declaration named `extension` inside `class_node` (#2071).
 * Defined in extract_defs.cpp, which lifts the block's members onto the type;
 * shared so call-scope attribution (extract_unified.cpp) names those members
 * the same way. */
bool cbm_csharp_is_extension_block(TSNode node, TSNode class_node, const char *source);

// Find a child node by kind string.
TSNode cbm_find_child_by_kind(TSNode parent, const char *kind);

// The arguments node of an Elixir call. tree-sitter-elixir gives it no field
// name, so it falls back to the second child. Null when there is none.
TSNode cbm_elixir_call_args(TSNode node);

// Find every child node matching `kind` (unlike cbm_find_child_by_kind,
// which stops at the first match). Writes up to `max` nodes into `out` (NULL:
// only count them); returns how many were found. Repeated sibling nodes of the
// same kind are common in some grammars (e.g. C# stacks each `[Attr]` as its own
// attribute_list child) — upstream #1692.
int cbm_find_children_by_kind(TSNode parent, const char *kind, TSNode *out, int max);

// Check if node kind matches a set of types (NULL-terminated array of strings).
bool cbm_kind_in_set(TSNode node, const char **types);

// Free the calling thread's cbm_kind_in_set bitset cache (call at thread/process
// teardown so the thread-local cache is not reported as a leak).
void cbm_kind_in_set_free_cache(void);

/* Index of the '}' that closes the first '{' at or after `i`, or -1 when a '}'
 * comes first or none closes it by `end_line`. *line is the line of `i` and
 * follows the scan. Comments, literals and directive lines are skipped. */
int cbm_closing_brace(const char *src, int len, int i, uint32_t *line, uint32_t end_line);

/* C/C++/CUDA: the byte at which a class body really ends. An #if inside a
 * member initializer list keeps the grammar from closing the class, and its
 * body then runs to the end of the file (leveldb's Limiter): with an error in
 * the body, the text's own `};` decides. Otherwise, and for every other
 * language, the parsed end. `ctx` (may be NULL) memoizes the scan. */
uint32_t cbm_class_body_end(CBMExtractCtx *ctx, TSNode body, CBMLanguage lang, const char *source);

/* `inner` lies in class_node's parse, but starts after the class's real end. */
bool cbm_outside_class_text(CBMExtractCtx *ctx, TSNode class_node, TSNode inner, CBMLanguage lang,
                            const char *source);

/* The members of a class body (or any block), flattened through conditional
 * blocks: a method, field or nested class inside #if/#ifdef/#else/#elif
 * (cbm_conditional_block_types) is still a member of its class (upstream
 * 42a93202). One tree cursor: linear in the body's width, no recursion and no
 * depth cap -- the grammars nest an #elif chain one level per arm (upstream
 * 66c55adb). Call cbm_member_iter_done when finished. */
typedef struct {
    TSTreeCursor cursor;
    const char **conditional;
    int depth; /* conditional blocks entered below the body */
    bool started;
    bool named; /* yield named nodes only */
    /* Only members that start in [from, until); set after init to stop at, or
     * to resume from, the text's own end of the class (cbm_class_body_end). */
    uint32_t from;
    uint32_t until;
} CBMMemberIter;

void cbm_member_iter_init(CBMMemberIter *it, TSNode body, CBMLanguage lang, bool named);
bool cbm_member_iter_next(CBMMemberIter *it, TSNode *out);
void cbm_member_iter_done(CBMMemberIter *it);

// Check if node has an ancestor of the given kind, within max_depth levels.
bool cbm_has_ancestor_kind(TSNode node, const char *kind, int max_depth);

// Growable pending-node stack for the iterative AST walkers.
//
// No work cap may decide graph content, so walker stacks never truncate: a
// walker starts on a small caller-owned on-stack chunk (`inline_buf`) and spills
// to the heap only for trees whose pending set outgrows it. Traversal order is
// unaffected by where the frames live. Ensures room for `need` frames in total;
// on success `*items`/`*cap` describe the (possibly moved) stack and true is
// returned. On allocation failure the stack is left intact, the failure is
// logged at error level under "extract.walk_stack_alloc_failed"
// (walker=<walker>), and false is returned -- the caller then reports its
// documented failure sentinel instead of a truncated result.
bool cbm_walk_stack_reserve(void **items, int *cap, int need, size_t elem_size,
                            const void *inline_buf, const char *walker);

// Release a stack grown by cbm_walk_stack_reserve (no-op for the inline chunk).
void cbm_walk_stack_release(void *items, const void *inline_buf);

// Sentinel reported by the walkers below when their pending stack could not be
// grown (allocation failure): the metric is unavailable, never an undercount.
#define CBM_WALK_METRIC_UNAVAILABLE (-1)

// Count nodes of given kinds in subtree (for complexity metric).
// Returns CBM_WALK_METRIC_UNAVAILABLE on allocation failure.
int cbm_count_branching(TSNode node, const char **branching_types);

// Per-function structural complexity, computed in a single AST walk.
typedef struct {
    int cyclomatic;       // branching-node count (matches def.complexity)
    int cognitive;        // nesting-weighted flow-break count (Campbell-style approximation)
    int loop_count;       // total loop constructs in the body
    int loop_depth;       // maximum nested-loop depth — structural bottleneck proxy
    int max_access_depth; // deepest chained member/subscript access (a.b.c.d → 4) — structure smell
} cbm_complexity_t;

// Compute the metrics above in one traversal of `node`'s subtree.
// `branching_types` is the language's branching node-type set.
// On allocation failure every field is CBM_WALK_METRIC_UNAVAILABLE.
void cbm_compute_complexity(TSNode node, const char **branching_types, cbm_complexity_t *out);

// Is `kind` a loop construct node type? Language-agnostic curated set (for/while/
// do/foreach/repeat/loop variants). Exposed so the unified walk can track loop
// nesting at call sites without re-deriving the set.
bool cbm_is_loop_node_type(const char *kind);

// Is this a module-level node? (not nested inside function/class body)
bool cbm_is_module_level(TSNode node, CBMLanguage lang);

// Same check, but the node's PARENT is supplied directly — avoids the
// O(n) ts_node_parent rescan. Use at call sites iterating a known
// parent's children (the common case). `parent` is the parent of the
// node being classified.
bool cbm_is_module_level_p(TSNode parent, CBMLanguage lang);

/* QN of a Go `init` function_declaration (upstream #1910): base_qn +
 * "#<file basename>:<N>", N = its 1-based ordinal among the file's top-level
 * `init`s. The ONE formula for the def extractor, compute_func_qn and the Go
 * LSP's enclosing-function QN. A NULL base_qn or rel_path returns base_qn. */
const char *cbm_go_init_qn(CBMArena *a, const char *base_qn, const char *rel_path, TSNode fn_node,
                           const char *source);

// --- FQN computation ---

// Compute qualified name: project.rel_path_parts.name
char *cbm_fqn_compute(CBMArena *a, const char *project, const char *rel_path, const char *name);

// Module QN (file without name): project.rel_path_parts
char *cbm_fqn_module(CBMArena *a, const char *project, const char *rel_path);

// Language-aware module QN. For directory-module languages (Java package, Go
// package) the module is derived from the CONTAINING DIRECTORY (the filename
// stem is NOT baked in): `Outer.java` at root -> "proj", `myapp/db/conn.go` ->
// "proj.myapp.db". For every OTHER language this returns exactly what
// cbm_fqn_module returns (no behavior change).
char *cbm_fqn_module_source_lang(CBMArena *a, const char *project, const char *rel_path,
                                 CBMLanguage lang);

// Language-aware symbol QN. For directory-module languages this is the
// directory-based module + "." + name (so a top-level class `Outer` in
// `Outer.java` is "proj.Outer", not "proj.Outer.Outer"). For every other
// language this is exactly cbm_fqn_compute (no behavior change).
char *cbm_fqn_compute_source_lang(CBMArena *a, const char *project, const char *rel_path,
                                  const char *name, CBMLanguage lang);

// Folder QN: project.dir_parts
char *cbm_fqn_folder(CBMArena *a, const char *project, const char *rel_dir);

/* Flatten a JS/TS `template_string` node into plain text: string fragments are
 * kept verbatim and each ${...} substitution becomes the "{}" placeholder, so
 * client-side URLs built from template literals share the canonical parameter
 * shape that server-side route paths already use. NULL when empty/oversized. */
const char *cbm_template_string_text(CBMArena *a, TSNode node, const char *source);

/* CommonJS `const { m, n: c } = require('./x');` at the top level of a file, every entry
 * a plain or renamed name: the statement binds the members `m` and `n` of that module as
 * `import { m, n as c } from './x'` does (upstream 5ea878ef). `declarator` is the
 * variable_declarator. Defaults, rest, nested patterns, a package specifier and a require
 * inside a function are not this shape. */
bool cbm_cjs_flat_require_pattern(TSNode declarator, const char *source);

/* The member and the local name of one entry of such a pattern; false for a comment. */
bool cbm_cjs_flat_pattern_entry(TSNode entry, TSNode *member, TSNode *local);

#ifdef __cplusplus
}
#endif

#endif // CBM_HELPERS_H
