#ifndef CBM_H
#define CBM_H

#include <stdint.h>
#include <stdbool.h>
#include "arena.h"
#include "tree_sitter/api.h"

// Language enum mirrors lang.Language in Go.
// Order must match lang_specs.c tables.

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CBM_LANG_GO = 0,
    CBM_LANG_PYTHON,
    CBM_LANG_JAVASCRIPT,
    CBM_LANG_TYPESCRIPT,
    CBM_LANG_TSX,
    CBM_LANG_RUST,
    CBM_LANG_JAVA,
    CBM_LANG_CPP,
    CBM_LANG_CSHARP,
    CBM_LANG_PHP,
    CBM_LANG_LUA,
    CBM_LANG_SCALA,
    CBM_LANG_KOTLIN,
    CBM_LANG_RUBY,
    CBM_LANG_C,
    CBM_LANG_BASH,
    CBM_LANG_ZIG,
    CBM_LANG_ELIXIR,
    CBM_LANG_HASKELL,
    CBM_LANG_OCAML,
    CBM_LANG_OBJC,
    CBM_LANG_SWIFT,
    CBM_LANG_DART,
    CBM_LANG_PERL,
    CBM_LANG_GROOVY,
    CBM_LANG_ERLANG,
    CBM_LANG_R,
    CBM_LANG_HTML,
    CBM_LANG_CSS,
    CBM_LANG_SCSS,
    CBM_LANG_YAML,
    CBM_LANG_TOML,
    CBM_LANG_HCL,
    CBM_LANG_SQL,
    CBM_LANG_DOCKERFILE,
    // New languages (v0.5 expansion)
    CBM_LANG_CLOJURE,
    CBM_LANG_FSHARP,
    CBM_LANG_JULIA,
    CBM_LANG_VIMSCRIPT,
    CBM_LANG_NIX,
    CBM_LANG_COMMONLISP,
    CBM_LANG_ELM,
    CBM_LANG_FORTRAN,
    CBM_LANG_CUDA,
    CBM_LANG_COBOL,
    CBM_LANG_VERILOG,
    CBM_LANG_EMACSLISP,
    CBM_LANG_JSON,
    CBM_LANG_XML,
    CBM_LANG_MARKDOWN,
    CBM_LANG_MAKEFILE,
    CBM_LANG_CMAKE,
    CBM_LANG_PROTOBUF,
    CBM_LANG_GRAPHQL,
    CBM_LANG_VUE,
    CBM_LANG_SVELTE,
    CBM_LANG_MESON,
    CBM_LANG_GLSL,
    CBM_LANG_INI,
    // Scientific/math languages
    CBM_LANG_MATLAB,
    CBM_LANG_LEAN,
    CBM_LANG_FORM,
    CBM_LANG_MAGMA,
    CBM_LANG_WOLFRAM,
    CBM_LANG_SOLIDITY,
    CBM_LANG_TYPST,
    CBM_LANG_GDSCRIPT,
    CBM_LANG_GLEAM,
    CBM_LANG_POWERSHELL,
    CBM_LANG_PASCAL,
    CBM_LANG_DLANG,
    CBM_LANG_NIM,
    CBM_LANG_SCHEME,
    CBM_LANG_FENNEL,
    CBM_LANG_FISH,
    CBM_LANG_AWK,
    CBM_LANG_ZSH,
    CBM_LANG_TCL,
    CBM_LANG_ADA,
    CBM_LANG_AGDA,
    CBM_LANG_RACKET,
    CBM_LANG_ODIN,
    CBM_LANG_RESCRIPT,
    CBM_LANG_PURESCRIPT,
    CBM_LANG_NICKEL,
    CBM_LANG_CRYSTAL,
    CBM_LANG_TEAL,
    CBM_LANG_HARE,
    CBM_LANG_PONY,
    CBM_LANG_LUAU,
    CBM_LANG_JANET,
    CBM_LANG_SWAY,
    CBM_LANG_NASM,
    CBM_LANG_ASSEMBLY,
    CBM_LANG_ASTRO,
    CBM_LANG_BLADE,
    CBM_LANG_JUST,
    CBM_LANG_GOTEMPLATE,
    CBM_LANG_TEMPL,
    CBM_LANG_LIQUID,
    CBM_LANG_JINJA2,
    CBM_LANG_PRISMA,
    CBM_LANG_HYPRLANG,
    CBM_LANG_DOTENV,
    CBM_LANG_DIFF,
    CBM_LANG_WGSL,
    CBM_LANG_KDL,
    CBM_LANG_JSON5,
    CBM_LANG_JSONNET,
    CBM_LANG_RON,
    CBM_LANG_THRIFT,
    CBM_LANG_CAPNP,
    CBM_LANG_PROPERTIES,
    CBM_LANG_SSHCONFIG,
    CBM_LANG_BIBTEX,
    CBM_LANG_STARLARK,
    CBM_LANG_BICEP,
    CBM_LANG_CSV,
    CBM_LANG_REQUIREMENTS,
    CBM_LANG_HLSL,
    CBM_LANG_VHDL,
    CBM_LANG_SYSTEMVERILOG,
    CBM_LANG_DEVICETREE,
    CBM_LANG_LINKERSCRIPT,
    CBM_LANG_GN,
    CBM_LANG_KCONFIG,
    CBM_LANG_BITBAKE,
    CBM_LANG_SMALI,
    CBM_LANG_TABLEGEN,
    CBM_LANG_ISPC,
    CBM_LANG_CAIRO,
    CBM_LANG_MOVE,
    CBM_LANG_SQUIRREL,
    CBM_LANG_FUNC,
    CBM_LANG_REGEX,
    CBM_LANG_JSDOC,
    CBM_LANG_RST,
    CBM_LANG_BEANCOUNT,
    CBM_LANG_MERMAID,
    CBM_LANG_PUPPET,
    CBM_LANG_PO,
    CBM_LANG_GITATTRIBUTES,
    CBM_LANG_GITIGNORE,
    CBM_LANG_SLANG,
    CBM_LANG_LLVM_IR,
    CBM_LANG_SMITHY,
    CBM_LANG_WIT,
    CBM_LANG_TLAPLUS,
    CBM_LANG_PKL,
    CBM_LANG_GOMOD,
    CBM_LANG_APEX,
    CBM_LANG_SOQL,
    CBM_LANG_SOSL,
    CBM_LANG_KUSTOMIZE, // kustomization.yaml — Kubernetes overlay tool
    CBM_LANG_K8S,       // Generic Kubernetes manifest (apiVersion: detected)
    CBM_LANG_PINE,      // Pine Script (TradingView indicator / strategy language)
    CBM_LANG_MOJO,      // Mojo
    CBM_LANG_COUNT
} CBMLanguage;

// --- Extraction result structs ---

typedef struct {
    const char *name;           // short name
    const char *qualified_name; // project.path.name
    const char *label;          // "Function", "Method", "Class", "Variable", "Module"
    const char *file_path;      // relative path
    uint32_t start_line;
    uint32_t end_line;
    const char *signature;     // parameter text (NULL if none)
    const char *return_type;   // return type text (NULL if none)
    const char *receiver;      // Go method receiver (NULL if none)
    const char *docstring;     // leading doc comment (NULL if none)
    const char *parent_class;  // enclosing class QN for methods (NULL if none)
    const char **decorators;   // NULL-terminated array (NULL if none)
    const char **base_classes; // NULL-terminated array (NULL if none)
    const char **param_names;  // NULL-terminated array (NULL if none)
    const char **param_types;  // NULL-terminated array (NULL if none)
    const char **return_types; // NULL-terminated array (NULL if none)
    const char *route_path;    // HTTP route path from decorator (e.g., "/api/users") or NULL
    const char *route_method;  // HTTP method from decorator (e.g., "POST") or NULL
    int complexity;            // cyclomatic complexity
    int cognitive;             // cognitive complexity (nesting-weighted)
    int loop_count;            // number of loop constructs in the body
    int loop_depth;            // max nested-loop depth (bottleneck proxy)
    bool is_recursive;         // body contains a direct self-call (seed for "recursive")
    int param_count;           // number of parameters (large = complexity smell)
    int max_access_depth;      // deepest chained member/subscript access (a.b.c.d)
    int linear_scan_in_loop;   // count of linear-scan calls (find/contains/indexOf) inside loops
    int alloc_in_loop;         // count of allocation/append calls inside loops
    bool recursion_in_loop;    // a self-call occurs inside a loop body
    bool unguarded_recursion;  // recursive with no self-call guarded by a conditional
    int lines;                 // body line count
    uint32_t *fingerprint;     // MinHash fingerprint (arena-allocated, K values) or NULL
    int fingerprint_k;         // number of hash values (CBM_MINHASH_K or 0)
    bool is_exported;
    bool is_abstract;
    bool is_test;
    bool is_entry_point;
    const char *structural_profile; // AST structural profile (arena-allocated) or NULL
    const char *body_tokens;     // space-separated raw identifier tokens from body (arena) or NULL
    const char *declaration_key; // C/C++ scope and parameter-token identity, or NULL
    uint32_t definition_offset;  // Original source byte offset for C-family callable identity.
    /* Set when this FILE holds two or more definitions with this QN and label
     * (`#if`/`#else` twins, a macro redefined per platform, overloads): the
     * graph keeps one node per QN, and this lists every one of those
     * definitions' line spans, the surviving one included, as a JSON array
     * sorted by start line: [{"start":10,"end":14},{"start":20,"end":26}].
     * Carried by the definition the graph keeps for the file (the last by
     * start line), which makes it the node's `variants` property. NULL on
     * every other definition, and in every language outside
     * cbm_is_c_preprocessor_lang. */
    const char *variants;
    /* Go only (upstream #2033): the raw aliased type text of an identity alias
     * `type A = B` ("B"). Carried to the cross-file registries so a method call
     * on A from another file follows the alias to B's method set. NULL for a
     * defined type `type A B` (its method set is its own) and in every other
     * language. Tail field: zero-init stays valid. */
    const char *alias_target;
    /* A member the compiler writes and the source never spells (a Java
     * record's implicit accessor: "record"), or NULL. The node carries it as
     * the `generated` property, and the pipeline registers such a definition
     * by qualified name only, so no short-name guess can land on it
     * (pipeline.h cbm_def_generated; upstream 729ce339, where it is an
     * extra_props pair this fork does not have). Tail field: zero-init stays
     * valid. */
    const char *generated;
    /* Path a client interface method requests (Retrofit @GET("v1/x")), or
     * NULL; route_method is then its verb and route_path is NULL. The route
     * pass emits HTTP_CALLS to the Route instead of HANDLES (upstream
     * a031122a). Tail field. */
    const char *client_route_path;
    /* Go only: the type a package-level `var`/`const` declares, or the type
     * its single initializer spells (`T{}` is T, `&T{}` and `new(T)` are *T,
     * a const block's bare spec repeats the previous one's). It reaches the
     * cross-file LSP as the Variable's type (go_lsp.cpp, package-level values)
     * and is never written to the graph. NULL for anything else and in every
     * other language (upstream dc81846a). Tail field: zero-init stays valid. */
    const char *value_type;
    /* Go only: the types a struct or an interface embeds, '|'-joined as written
     * ("logging.LogHolder|*Base"). The cross-file LSP promotes their members
     * (go_lsp.cpp, embedded-member promotion); no graph edge is drawn from it.
     * NULL when none and in every other language (upstream 18d5f14e). Tail
     * field: zero-init stays valid. */
    const char *go_embedded;
    /* Go and C++. C++: the parameters of the innermost template_declaration
     * around a function, by position ("T||U", empty for a parameter with no
     * usable name), so the C++ LSP can bind explicit template arguments.
     * Go: the type parameters a declaration introduces, '|'-joined
     * ("K|V"): a generic function's own, a generic receiver's
     * (`func (b Box[T]) Get() T`), a generic type's (`type Box[T any]`). The
     * pipeline spells them `any` in the texts it hands the cross-file LSP, so
     * no registrar reads `T` as the package's type T (fork-side stand-in for
     * upstream b8e7c1e4). NULL when none and in every other language. Tail
     * field: zero-init stays valid. */
    const char *go_type_params;
    /* Protobuf service only: its full name ("shop.v1.Cart"), or NULL when the
     * .proto states no package. The node carries it as the `grpc_service`
     * property; it tells services of one name apart (pass_route_nodes.cpp;
     * upstream 6e2b5395, where it is an extra_props pair this fork does not
     * have). Tail field: zero-init stays valid. */
    const char *grpc_service;
    /* C++ and CUDA: "parse" when the definition's lines overlap a parse error,
     * or it is inside a type whose lines do; else NULL. Its name, label, scope
     * or bases may then be misread. The node carries it as the `uncertain`
     * property, and a rule that REFUSES an edge on what a definition says or
     * lacks must leave such a one alone (pipeline.h
     * cbm_cpp_suppress_foreign_member_call). Tail field: zero-init stays
     * valid. */
    const char *uncertain;
    /* PHP only: each base_classes entry as the full name it stands for where
     * the class is written (`\A\B\C`: the namespace and the `use` aliases
     * applied), aligned with base_classes, which keeps the short names. NULL
     * when no base is in a namespace, and in a file of several namespaces
     * (upstream 4bc7d9dd, CBMDefTypeFacts.base_fqns). Tail field: zero-init
     * stays valid. */
    const char **php_base_fqns;
} CBMDefinition;

/* Node-properties key of CBMDefinition.uncertain. */
#define CBM_PROP_UNCERTAIN "uncertain"

/* Node-properties key of CBMDefinition.generated. */
#define CBM_PROP_GENERATED "generated"
/* Node-properties key of CBMDefinition.grpc_service. */
#define CBM_PROP_GRPC_SERVICE "grpc_service"

typedef struct {
    uint32_t byte_offset;
    const char *qualified_name;
} CBMOverload;

/* Argument captured from a call expression */
typedef struct {
    const char *expr;    // raw expression text ("payload.info", "MY_URL", "'hello'")
    const char *value;   // resolved string value or NULL (constant propagation)
    const char *keyword; // keyword name if keyword arg ("url", "topic_id"), NULL if positional
    int index;           // positional index (0-based)
} CBMCallArg;

#define CBM_MAX_CALL_ARGS 8

/* The qualified name of a C-preprocessor macro (`#define NAME ...` in C, C++,
 * CUDA, Objective-C, GLSL, ISPC) is `<module QN>.<NAME>#macro`. C keeps macros
 * apart from ordinary identifiers, so a macro and a function, type, variable or
 * enumerator may legally share a name in one file; the fence gives the macro
 * an identity of its own, and the plain `<module QN>.<NAME>` always belongs to
 * the definition. `name` stays NAME and the label stays "Macro".
 *
 * Tie rule for anything that resolves a NAME or a plain QN to a node: the
 * definition is the target, and the macro only when no definition is visible. */
#define CBM_MACRO_QN_SUFFIX "#macro"

typedef struct {
    const char *callee_name;        // raw callee text ("pkg.Func", "foo")
    const char *enclosing_func_qn;  // QN of enclosing function (or module QN)
    const char *first_string_arg;   // first string literal argument (URL, topic, key) or NULL
    const char *second_arg_name;    // second argument identifier (handler ref) or NULL
    CBMCallArg *args;               // arena-owned captured arguments; NULL when arg_count is zero
    int arg_count;                  // number of captured arguments
    int loop_depth;                 // enclosing loop nesting at the call site
    int branch_depth;               // enclosing branch nesting at the call site
    int start_line;                 // 1-based source line of the call (for def range-match)
    uint32_t source_byte;           // Source byte offset plus one, or zero when unavailable.
    bool requires_typed_resolution; // Implicit operators and C++ `x.f<T>()`: no name-only fallback.
    bool is_method;                 // method/member call with an UNRESOLVED receiver. Perl:
                                    // arrow/method call ($obj->m). TS/JS/TSX: member call
                                    // x.foo() whose receiver is not this/super. Python:
                                    // x.foo() where x is not self/cls/super() and is not
                                    // rooted in an imported name. Read by the weak-member
                                    // guard. Default false.
    bool callee_is_locally_bound;   // bare call foo() (JS/TS: also a JSX tag <Foo/>) whose
                                    // callee is bound inside an enclosing function, so it
                                    // cannot be another foo of the project. Python: a
                                    // parameter of a function or lambda. JS/TS: a parameter
                                    // or a variable that holds a value (extract_unified.cpp).
                                    // Read by the weak-local-binding guard. Default false.
    bool receiver_is_self_attribute; // Python member call whose receiver is an attribute
                                     // chain rooted at self/cls but not self/cls itself
                                     // (self.compiler.apply_converters()). An object the
                                     // class owns, not a parameter: read by the weak-member
                                     // guard's unique-name exemption. Default false.
    bool receiver_is_amd_dependency; // JS/TS member call x.foo() whose receiver root x is a
                                     // parameter the factory of an enclosing AMD
                                     // define([...], fn) / require([...], fn) binds to a
                                     // dependency (#1128). Not an import (no IMPORTS
                                     // edge): read by the same-module bound-receiver
                                     // guard. Default false.
} CBMCall;

typedef struct {
    const char *local_name;  // local alias or name
    const char *module_path; // resolved module path / QN
    /* JS/TS: the statement binds no local name (side-effect `import './x'`,
     * re-export, bare `require('x').y`), so local_name is the path's last
     * segment, not a binding the file can call through (#1128). Default false. */
    bool local_name_synthesized;
    bool type_checking_only; // Python: under a module-level `if TYPE_CHECKING:`
    bool function_scope;     // Python: inside a def body; binds a local of that def only
    /* JS/TS: `const { m, n: c } = require('./x')` (cbm_cjs_flat_require_pattern) has one
     * row per name beside the module's own row; this is the member the name takes out of
     * the module (`m`, `n`). NULL for every other import. */
    const char *require_member;
} CBMImport;

/* True when an import binds its local name in the module scope at runtime. A
 * Python import under `if TYPE_CHECKING:` exists for annotations only: a call
 * through that name cannot happen. An import inside a def binds a local of
 * that def: a call elsewhere in the file never goes through it. No CALLS
 * import map may bind either (an import_map edge through it would be
 * fabricated by construction); the Python LSP binds both where they stand. THE
 * one rule every CALLS import-map builder applies. */
static inline bool cbm_import_binds_runtime_name(const CBMImport *imp) {
    return imp && !imp->type_checking_only && !imp->function_scope;
}

typedef struct {
    const char *ref_name;          // referenced identifier
    const char *enclosing_func_qn; // QN of enclosing function (or module QN)
    bool is_member_access;         // token is the member half of a selector (Go x.f --
                                   // field_identifier). The extractor strips the
                                   // receiver, so this is the only surviving record of
                                   // selector shape (#1962). Default false.
} CBMUsage;

typedef struct {
    const char *exception_name;    // exception class/type name
    const char *enclosing_func_qn; // QN of enclosing function
} CBMThrow;

typedef struct {
    const char *var_name;          // variable name
    const char *enclosing_func_qn; // QN of enclosing function
    bool is_write;                 // true = write, false = read
    bool is_member_access;         // var_name is the field half of a selector/member LHS
                                   // (`t.err = x` -> "err"); the receiver is stripped, so
                                   // this is the only record of selector shape (#1962)
} CBMReadWrite;

typedef struct {
    const char *type_name;         // referenced type/class name
    const char *enclosing_func_qn; // QN of enclosing function
} CBMTypeRef;

typedef struct {
    const char *env_key;           // environment variable key
    const char *enclosing_func_qn; // QN of enclosing function
} CBMEnvAccess;

typedef struct {
    const char *var_name;          // variable being assigned
    const char *type_name;         // class/type name of RHS constructor
    const char *enclosing_func_qn; // QN of enclosing function
} CBMTypeAssign;

// String reference: URL, config key, or async target found in source.
// Extracted from string literals during AST walk.
typedef enum {
    CBM_STRREF_URL = 0,    // REST path or full URL
    CBM_STRREF_CONFIG = 1, // config file path or env var key
} CBMStringRefKind;

typedef struct {
    const char *value;             // the string literal content
    const char *enclosing_func_qn; // QN of enclosing function
    const char *key_path;          // dotted key path from YAML/JSON nesting (NULL if flat)
    CBMStringRefKind kind;         // URL, CONFIG
} CBMStringRef;

/* Infrastructure binding: topic/queue → endpoint URL.
 * Extracted from YAML/HCL/JSON subscription/scheduler configs.
 * Used by pass_route_nodes to connect async Route nodes to handler services. */
typedef struct {
    const char *source_name; // topic, queue, or schedule name
    const char *target_url;  // push_endpoint, uri, or http_target URL
    const char *broker;      // "pubsub", "cloud_tasks", "cloud_scheduler", "sqs", "kafka"
} CBMInfraBinding;

/* Pub/sub channel participation.  One record per emit() or on()/addListener()
 * call detected in source — the receiver (e.g. Socket.IO client, EventEmitter
 * instance) is intentionally NOT identified; matching is by channel_name
 * across files, which captures the common pattern of one logical bus per
 * service.  Transport disambiguates Socket.IO vs EventEmitter vs future
 * detectors (Kafka, Cloud Pub/Sub, etc.). */
typedef enum {
    CBM_CHANNEL_EMIT = 0,
    CBM_CHANNEL_LISTEN = 1,
} CBMChannelDirection;

typedef struct {
    const char *channel_name;      // literal channel name (e.g. "user.created")
    const char *transport;         // "socketio", "event_emitter", ...
    const char *enclosing_func_qn; // QN of the function containing the emit/on call
    CBMChannelDirection direction;
} CBMChannel;

/* Python: one annotated instance field of a class -- `x: T` or `x: T = v` in
 * the class body, `self.x: T = v` in __init__, or `self.x = p` where `p` is an
 * annotated __init__ parameter. Not a graph node: it only carries the field's
 * declared type to the cross-file LSP, so `obj.x.m()` on a class imported
 * from another file can be typed (#1277). */
typedef struct {
    const char *class_qn;   // QN of the owning class
    const char *field_name; // attribute name
    const char *type_text;  // raw annotation text, resolved later per file
} CBMFieldType;

// Rust: impl Trait for Struct
typedef struct {
    const char *trait_name;  // trait name (raw text)
    const char *struct_name; // struct/type name (raw text)
} CBMImplTrait;

// LSP-resolved call: high-confidence type-aware call resolution
typedef struct CBMResolvedCall {
    const char *caller_qn; // enclosing function QN
    const char *callee_qn; // resolved target QN (fully qualified)
    const char *strategy;  // "lsp_type_dispatch", "lsp_direct", etc.
    float confidence;      // 0.90-0.95
    const char *reason;    // diagnostic label for unresolved calls (NULL if resolved)
#ifdef __cplusplus
    uint32_t source_byte;
    // Nonzero only for a resolved binary operator; used to materialize deferred sites.
    uint32_t binary_operator_line;
#else
    uint32_t source_byte;
    uint32_t binary_operator_line;
#endif
} CBMResolvedCall;

typedef struct {
    CBMResolvedCall *items;
    int count;
    int cap;
} CBMResolvedCallArray;

/* LSP refinement status (#1527): existing parser/no-op exits are separate
 * from these explicit evaluator failures. A failed walk drops its own output
 * and the file is reported as lsp_skipped (CBM_LSP_SKIP_EVAL_*). */
typedef enum {
    CBM_LSP_COMPLETE = 0,
    CBM_LSP_MEMO_FAILED,
    CBM_LSP_DEPTH_EXCEEDED,
    CBM_LSP_SCOPE_FAILED,
} CBMLSPStatus;

// Growable arrays used during extraction.
typedef struct {
    CBMDefinition *items;
    int count;
    int cap;
} CBMDefArray;

typedef struct {
    CBMCall *items;
    int count;
    int cap;
} CBMCallArray;

typedef struct {
    CBMImport *items;
    int count;
    int cap;
} CBMImportArray;

typedef struct {
    CBMUsage *items;
    int count;
    int cap;
} CBMUsageArray;

typedef struct {
    CBMThrow *items;
    int count;
    int cap;
} CBMThrowArray;

typedef struct {
    CBMReadWrite *items;
    int count;
    int cap;
} CBMRWArray;

typedef struct {
    CBMTypeRef *items;
    int count;
    int cap;
} CBMTypeRefArray;

typedef struct {
    CBMEnvAccess *items;
    int count;
    int cap;
} CBMEnvAccessArray;

typedef struct {
    CBMTypeAssign *items;
    int count;
    int cap;
} CBMTypeAssignArray;

typedef struct {
    CBMStringRef *items;
    int count;
    int cap;
} CBMStringRefArray;

typedef struct {
    CBMInfraBinding *items;
    int count;
    int cap;
} CBMInfraBindingArray;

typedef struct {
    CBMImplTrait *items;
    int count;
    int cap;
} CBMImplTraitArray;

typedef struct {
    CBMChannel *items;
    int count;
    int cap;
} CBMChannelArray;

// Why a file's LSP walks were skipped (CBMFileResult.lsp_skip_reason).
typedef enum {
    CBM_LSP_SKIP_NONE = 0,
    CBM_LSP_SKIP_PARSE_BUDGET = 1, // the parse alone used more than its share of the budget
    CBM_LSP_SKIP_FILE_BUDGET = 2,  // parse plus unified walk used the whole budget
    CBM_LSP_SKIP_WALK_BUDGET = 3,  // the unified walk stopped at its budget (walk_truncated)
    CBM_LSP_SKIP_TEST_SEAM = 4,    // CBM_TEST_LSP_SKIP_ON named the file
    CBM_LSP_SKIP_TREE_DEPTH = 5,   // the tree is too deep for the recursive resolvers
    CBM_LSP_SKIP_EVAL_DEPTH = 6,   // an LSP walk stopped at the expression nesting limit
    CBM_LSP_SKIP_EVAL_MEMO = 7,    // an LSP walk stopped on an evaluation-memo failure
    CBM_LSP_SKIP_EVAL_SCOPE = 8,   // the Python package symbol scope could not be allocated
} CBMLspSkipReason;

// Stable lower_snake name of a CBMLspSkipReason, as the coverage report and the
// extract.lsp.skipped log line spell it.
const char *cbm_lsp_skip_reason_name(uint8_t reason);

/* Python symbol scope only: callers must establish the language explicitly.
 * A trailing .__init__ is omitted when a nonempty prefix precedes it; raw
 * Module/file identity is unchanged. NULL returns zero. */
size_t cbm_fqn_symbol_scope_len(const char *module_qn);

/* Whether the QNs of the definitions of the file at `rel_path` leave out its
 * stem while its Module QN keeps it: `index` (index.ts, index.py, index.svelte;
 * app/index.py defines proj.app.Child). The QN builders do so for a stem that
 * is exactly `index`; the Module QN alone cannot tell app/x.index.py from
 * app/x/index.py, so the path decides. On true `*scope_len` is the length of
 * the prefix of `module_qn` those definitions carry. */
bool cbm_fqn_index_scope(const char *rel_path, const char *module_qn, size_t *scope_len);

typedef struct {
    CBMFieldType *items;
    int count;
    int cap;
} CBMFieldTypeArray;

// Full extraction result for one file.
typedef struct {
    CBMArena arena; // owns all string memory

    CBMDefArray defs;
    CBMOverload *overloads; // Sparse source-offset map, sorted for call-scope lookup.
    int overload_count;
    CBMCallArray calls;
    int deferred_cpp_operator_count; // Binary expressions awaiting typed resolution.
    int pending_cpp_operator_count;  // Deferred expressions not proven to have builtin operands.
    void *cpp_operator_tracker;      // Temporary source-range tracker during local extraction.
    CBMImportArray imports;
    CBMUsageArray usages;
    CBMThrowArray throws;
    CBMRWArray rw;
    CBMTypeRefArray type_refs;
    CBMEnvAccessArray env_accesses;
    CBMTypeAssignArray type_assigns;
    CBMImplTraitArray impl_traits;       // Rust: impl Trait for Struct pairs
    CBMResolvedCallArray resolved_calls; // LSP-resolved calls (high confidence)
    /* C member access `a.b` / `a->b` typed by the C LSP: one row per
     * (enclosing function, owner field), callee_qn = the Field. The usage and
     * read/write resolvers bind a member through these rows; no call join
     * reads them. */
    CBMResolvedCallArray field_refs;
    CBMStringRefArray string_refs;       // URL/config string literals from AST
    CBMInfraBindingArray infra_bindings; // topic→URL pairs from IaC configs
    CBMChannelArray channels;            // Socket.IO / EventEmitter pub/sub participation
    CBMFieldTypeArray field_types;       // Python: annotated instance fields (#1277)

    const char *module_qn;      // module qualified name
    const char *namespace_name; // declared namespace/package (Java/Kotlin/C#/PHP), NULL if none
    // PHP (#1186): `use` imports proven to name a symbol OUTSIDE the project
    // (no project file declares the namespace). Local names and their dotted
    // QNs, parallel NULL-terminated arrays in `arena`; set by the pipeline's
    // IMPORTS writer on a full run. NULL / 0 = no evidence.
    const char **php_vendor_names;
    const char **php_vendor_qns;
    int php_vendor_count;
    const char **exports;     // NULL-terminated (NULL if none)
    const char **constants;   // NULL-terminated (NULL if none)
    const char **global_vars; // NULL-terminated (NULL if none)
    const char **macros;      // NULL-terminated, C/C++ only (NULL if none)
    /* The file's own doc, set on its File node: the Go package comment or
     * the Rust inner docs (//!). NULL for other languages and undocumented
     * files. */
    const char *module_doc;

    bool has_error;
    const char *error_msg;
    /* Best-effort parse-coverage signal (experimental). parse_incomplete is true
     * when the parse tree contains tree-sitter ERROR/MISSING nodes — constructs
     * in those regions are silently absent from the graph. error_ranges is a
     * compact "start-end,start-end" list of 1-based line ranges (arena-owned) or
     * NULL. This only marks what we can DETECT: the absence of a flag is NOT a
     * completeness guarantee. Callers should treat a flagged file as "prefer
     * grep here", never treat an unflagged file as provably complete. */
    bool parse_incomplete;
    /* #963: true when one range covers 80% or more of the file's lines. The file
     * WAS indexed, but pointing a reader at nearly every line tells them nothing,
     * so reports say "read the source" instead. Its main customers are non-C
     * languages: the preprocessed-parse refinement that narrows whole-file
     * ranges only runs for C, C++ and CUDA. Emitted as phase "parse_unusable"
     * (the older field emits "parse_partial" — historical, do not copy). */
    bool parse_unusable;
    const char *error_ranges;
    int error_region_count;
    bool is_test_file;
    int imports_count;
    TSTree *cached_tree; // retained parse tree (caller frees via cbm_free_tree)
    /* The parse alone used more than its share of the per-file budget: the
     * per-file LSP walk and the cross-file resolve skip this file (its
     * unified-extractor defs stay). Set by cbm_extract_file, honoured by
     * cbm_pxc_dispatch_file -- one site for every language and both drivers. */
    bool lsp_skipped;
    /* The unified walk stopped at its CPU budget: defs/calls/usages found up
     * to that point are kept, the rest of the file is not walked. Implies
     * lsp_skipped. */
    bool walk_truncated;
    /* Which rule set lsp_skipped (a CBMLspSkipReason), so the coverage report
     * can name it. CBM_LSP_SKIP_NONE while lsp_skipped is false. */
    uint8_t lsp_skip_reason;
    /* Size of this file's parse tree, and how much of it the unified walk got
     * through. Reported for a truncated or LSP-skipped file so the coverage
     * report says how much of it is missing, instead of leaving the gap
     * silent (upstream 8c1a9d61). */
    uint32_t tree_nodes;
    uint32_t walk_nodes_visited;
    CBMLanguage cached_lang; // language of cached tree (for parser selection)

    // Retained source bytes — copied into `arena` by the parallel
    // extract pass so the fused cross-file LSP step in resolve_worker
    // can run without re-reading the file from disk. NULL when the
    // file exceeded the per-file (100 MB) or total (2 GB) retention
    // cap; in that case the cross-file LSP step is skipped for this
    // file (defs/calls already extracted are unaffected).
    const char *source;
    int source_len;
} CBMFileResult;

// --- Enclosing function cache ---
// Avoids repeated parent-chain walks for nodes within the same function body.
// Each entry records a function's byte range and its precomputed QN.
#define EFC_SIZE 64 // power of 2 for fast modulo

typedef struct {
    uint32_t start_byte;
    uint32_t end_byte;
    const char *qn;
} EFCEntry;

typedef struct {
    EFCEntry entries[EFC_SIZE];
    int count;
} EFCache;

// --- GoogleTest bodies in the preprocessed second view ---

/* The raw line span of a function definition of the raw view, and its
 * qualified name: a GoogleTest definition the def walk named with
 * cbm_cpp_test_macro_name (`test`), or any other C/C++/CUDA function. */
typedef struct {
    uint32_t start_line;
    uint32_t end_line;
    const char *qualified_name;
    bool test;
} CBMTestSpan;

/* A top-level function definition of the preprocessed view (directly in the
 * translation unit or in a namespace body) by its bytes in that view, and the
 * raw test span its first and last lines map onto; span -1 when another
 * top-level definition of the view maps onto the same span. */
typedef struct {
    uint32_t start_byte;
    uint32_t end_byte;
    int span;
} CBMTestViewDef;

/* The C++ namespaces around a place in a file. `qn` is the scope they give the
 * symbols there, "<module>.a.b", NULL for none: an anonymous namespace adds no
 * segment, nor does an inline one (FORK: callers write its members as the
 * enclosing namespace's, and most libraries open it through a macro anyway),
 * nor one that a C header opens for C++ only, around content C reads as well
 * (`#ifdef __cplusplus`; redis: croaring's `namespace roaring`). `entity` names
 * the C++ entity, that last kind included: "a::b", empty for none. */
typedef struct {
    const char *qn;
    const char *entity;
    bool anonymous;
} CBMNamespaceScope;

/* From this byte (on this 1-based line) to the next mark, `scope` holds; NULL
 * outside every namespace. */
typedef struct {
    uint32_t start_byte;
    uint32_t line;
    const CBMNamespaceScope *scope;
} CBMNamespaceMark;

/* The namespaces of a C++/CUDA file, read off its raw text for every view of
 * it, so that a block only a macro opens (FMT_BEGIN_NAMESPACE) adds nothing in
 * any of them, in the header or in the .cc. `names`: every name the file opens
 * or aliases, inline ones included, each NUL-terminated, ended by an empty one.
 * `aliases`: pairs of a name and the dotted path it adds to a QN, in the same
 * form: the target of an alias, nothing for an inline namespace. */
typedef struct {
    const CBMNamespaceMark *marks;
    int count;
    const char *names;
    const char *aliases;
    const char *module_qn;
} CBMNamespaceMap;

/* What the preprocessed second view of a C/C++ file needs to name a test body
 * as the raw view did: the raw test definitions sorted by (start_line,
 * end_line), the preprocessor's 1-based map from expanded lines to raw lines
 * (0 = no raw line) with the lines that belong to the file itself, and the
 * view's top-level definitions that map onto a raw test span, in document
 * order (cbm_test_span_index_view). Also the raw text's namespaces (C++/CUDA). */
typedef struct {
    const CBMTestSpan *spans;
    int count;
    const uint32_t *raw_line_by_line;
    const uint8_t *in_main_file;
    int line_count;
    const CBMTestViewDef *view_defs;
    int view_def_count;
    const CBMNamespaceMap *namespaces;
} CBMTestSpanMap;

// --- Extraction context passed to sub-extractors ---

// Module-level string constant map (for constant propagation)
#define CBM_MAX_STRING_CONSTANTS 256
typedef struct {
    const char *names[CBM_MAX_STRING_CONSTANTS];
    const char *values[CBM_MAX_STRING_CONSTANTS];
    bool is_url_builder[CBM_MAX_STRING_CONSTANTS];
    int count;
} CBMStringConstantMap;

enum { CBM_CLASS_END_MEMO = 4 };

typedef struct {
    CBMArena *arena;
    /* Scratch for AST traversal, owned by the cbm_extract_file_impl call that
     * built this context and destroyed when it returns. Nothing a
     * CBMFileResult points at may be allocated here: `arena` is the result's
     * own, and it outlives extraction by the whole pipeline (#1997). NULL in a
     * context built without one, in which case the stacks fall back to
     * `arena`. */
    CBMArena *scratch;
    CBMFileResult *result;
    const char *source;
    int source_len;
    CBMLanguage language;
    const char *project;
    const char *rel_path;
    const char *module_qn;
    TSNode root;
    EFCache ef_cache;                      // enclosing function cache
    const char *enclosing_class_qn;        // enclosing class or C++ namespace, for def QNs
    CBMStringConstantMap string_constants; // module-level NAME = "value" pairs
    bool defer_cpp_operators; // Internal opt-in; preserve pending count without full call records.
    bool deduplicate_usages;
    void *usage_dedup; // Per-walk scratch set; never retained in the result.
    /* Doc-comment lookup state (extract_defs.cpp): the memo of parents' child
     * arrays, NULL until first used and allocated in `scratch`. */
    void *doc_memo;
    /* Per-file walk budget (thread CPU time, ns; 0 = unbounded). The unified
     * cursor walk checks it every 1024 nodes and stops when it is spent, so
     * no single file can hold a worker for minutes: a 23 MB single-expression
     * C# test file cost 346 s in usage stamping alone (tree-sitter's
     * ts_node_parent descends from the root, quadratic on a deep tree;
     * upstream 2026-09-14). What was extracted before the stop is kept.
     * The C/C++/CUDA preprocessed second pass shares the same absolute
     * deadline, so the budget covers the whole file, not one walk. */
    uint64_t walk_deadline_cpu_ns;
    bool walk_budget_exhausted;
    /* How many nodes the unified walk actually visited, whether or not it ran
     * out of budget, and the deepest tree level it reached. */
    uint32_t walk_nodes_visited;
    uint32_t walk_max_depth;
    /* Pre-filter for a walk whose output is mostly thrown away (the C
     * projection rescue in cbm.cpp keeps only what the raw pass lost). A
     * function the filter rejects is dropped before its docstring, complexity
     * and fingerprint are computed. It may only reject a def the caller would
     * discard anyway. NULL = keep every def. */
    bool (*keep_func_def)(void *arg, const CBMDefinition *def);
    void *keep_func_def_arg;
    /* C/C++/CUDA raw view of a file that gets a preprocessed second view: the
     * def walk records each function definition's span (CBMTestSpan, in
     * `scratch`), in walk order. Only when record_test_spans is set. */
    bool record_test_spans;
    CBMTestSpan *test_spans;
    int test_span_count;
    int test_span_cap;
    /* The preprocessed second view only: the raw view's test definitions and
     * the line map (cbm_test_span_owner_qn). NULL in every raw view. */
    const CBMTestSpanMap *pp_test_spans;
    /* Go: what each block's statements bind (extract_calls.cpp), NULL until a
     * route call asks; allocated in `scratch`. */
    void *go_block_bindings;
    /* C++/CUDA: the file's namespaces. NULL until a definition asks
     * (cbm_cpp_namespaces); allocated in `scratch`. The preprocessed and
     * projected views take the raw view's, so that every view names a
     * definition the same way. */
    const CBMNamespaceMap *cpp_namespaces;
    /* C/C++/CUDA: the last class bodies with a parse error and where the text
     * closes them (cbm_class_body_end). */
    struct {
        uint32_t start;
        uint32_t end;
        uint32_t close;
    } class_ends[CBM_CLASS_END_MEMO];
    int class_ends_next;
    /* PHP: the namespaces and class aliases of the file (php_names_at), NULL
     * until a class asks; allocated in `scratch`. */
    void *php_names;
} CBMExtractCtx;

// --- Public API ---

// Bind third-party allocators (tree-sitter, sqlite3) to mimalloc as
// defense-in-depth, so they never depend on the fragile MI_OVERRIDE symbol
// override (#424). MUST be called as the very first statement of main(), before
// any sqlite3_open*/sqlite3_initialize (SQLITE_CONFIG_MALLOC returns
// SQLITE_MISUSE once sqlite has initialized).
// Idempotent (static guard); intended for single-threaded startup. cbm_init()
// also calls it so non-main entry points (pipeline passes) still get the binds.
// In the test build (no CBM_BIND_TS_ALLOCATOR) this is a no-op.
void cbm_alloc_init(void);
/* SQLite allocates from a dedicated mimalloc heap per thread while this is on;
 * the index worker turns it on at its entry (its default heap holds the graph,
 * and SQLite churn on that heap pays a free-page search per allocation). Off
 * everywhere else: a thread-per-connection server would pin connection-lifetime
 * blocks to the heaps of dead threads. The switch exists in every build; it
 * changes nothing where the allocator binds are compiled out. */
void cbm_sqlite_dedicated_heap(bool on);
bool cbm_sqlite_dedicated_heap_enabled(void);

// Initialize the library. Call once at startup. Returns 0 on success.
int cbm_init(void);

// True when rel_path is in the crash-quarantine set — the newline-delimited list
// of files (CBM_INDEX_QUARANTINE_FILE) the crash supervisor pinned as crashers
// during its single-threaded recovery re-run. Loaded once, lazily; read-only
// after load. cbm_extract_file short-circuits such files to an empty result so no
// pass can crash on them; the pipeline extract loops call this to also REPORT the
// skip as phase="crash". Always false (cheap no-op) when the env var is unset.
bool cbm_index_is_quarantined(const char *rel_path);

// Phase a quarantined file was pinned under: "crash" (a fault signal) or "hang"
// (killed for making no progress). Returns NULL when rel_path is not quarantined.
// Drives the same lazy once-load as cbm_index_is_quarantined. Used by the pipeline
// extract loops to report the skip's phase in skipped[] (falls back to "crash").
const char *cbm_index_quarantine_phase(const char *rel_path);

// Crash-supervisor marker journal (parallel-safe): appends "S <rel_path>" /
// "D <rel_path>" to CBM_INDEX_MARKER_FILE. Files with an S but no D form the
// parent's crash/hang suspect set. No-ops when the env var is unset.
// cbm_extract_file journals its own start/done; long-running per-file phases
// (cross-LSP resolve) call these around their per-file work so a hang there
// is attributed to the RIGHT file instead of a stale extraction marker.
void cbm_index_mark_start(const char *rel_path);
void cbm_index_mark_done(const char *rel_path);

/* Parse one whole file as if its last line ended with "\n" (#2078). The
 * parser sees the source plus one virtual newline when the last byte is not
 * already one; the returned tree is then clamped back to `source_len`, so no
 * node range, point or text reaches past the real bytes. Every whole-file parse
 * goes through here, so a retained tree and a fallback re-parse agree. */
TSTree *cbm_parse_source(TSParser *parser, const char *source, uint32_t source_len,
                         TSParseOptions opts);

// Extract all data from one file. Caller must call cbm_free_result().
// source must remain valid for the duration of the call.
// Arena bytes cbm_extract_file attributed to each of its stages, summed over
// every file extracted in this process. The per-file result arena is what a
// full index holds until the resolve phase ends, so this says which stage
// fills it. Any out param may be NULL. Diagnostics only.
void cbm_get_arena_stage_bytes(uint64_t *parse, uint64_t *extract, uint64_t *lsp,
                               uint64_t *lsp_kept, uint64_t *pp);

// timeout_micros: per-file parse timeout in microseconds (0 = no timeout).
CBMFileResult *cbm_extract_file(const char *source, int source_len, CBMLanguage language,
                                const char *project, const char *rel_path, int64_t timeout_micros,
                                const char **extra_defines, // NULL-terminated, or NULL
                                const char **include_paths  // NULL-terminated, or NULL
);

// Opt-in for consumers that materialize operator sites after typed resolution.
// The default API preserves all textual operator candidates. Deferred results
// are not a complete textual call inventory: consult deferred_cpp_operator_count.
typedef struct {
    bool defer_cpp_operators;
    bool deduplicate_usages; // Keep one reference per enclosing scope, preserving first occurrence.
    /* The indexed repository root rel_path is relative to. The C-family
     * preprocessed pass resolves #include names against it (preprocessor.h):
     * a quoted name in the including file's directory, then the include_paths
     * that lie inside the root. NULL resolves none. Never the process working
     * directory (upstream 0fe36012). */
    const char *repo_root;
} CBMExtractOptions;
CBMFileResult *cbm_extract_file_with_options(const char *source, int source_len,
                                             CBMLanguage language, const char *project,
                                             const char *rel_path, int64_t timeout_micros,
                                             const char **extra_defines, const char **include_paths,
                                             const CBMExtractOptions *options);

// Append resolved binary operator sites to a deferred result after local/cross-file
// resolution. Repeated calls are safe and can consume newly appended resolutions.
// Returns the number of call records added; pending count remains diagnostic.
int cbm_materialize_deferred_cpp_operators(CBMFileResult *result);
void cbm_track_deferred_cpp_operator(CBMFileResult *result, uint32_t start, uint32_t end);
void cbm_discharge_builtin_cpp_operator(CBMFileResult *result, uint32_t start, uint32_t end);

// Free all memory associated with a result.
void cbm_free_result(CBMFileResult *result);

// Free only the cached tree from a result (caller retained it for reuse).
void cbm_free_tree(CBMFileResult *result);

// Free a standalone TSTree pointer (for Go layer cleanup).
void cbm_free_tree_ptr(TSTree *tree);

// Reset the thread-local parser's internal state, releasing slab-allocated
// subtrees. Must be called BEFORE cbm_slab_reset_thread() so the slab rebuild
// doesn't corrupt live parser state.
void cbm_reset_thread_parser(void);

// Destroy the thread-local parser. Call on worker thread exit.
void cbm_destroy_thread_parser(void);

// Shutdown the library. Call once at exit.
void cbm_shutdown(void);

// Profiling: get accumulated parse/extraction times and file count.
typedef struct {
    uint64_t *parse_ns;
    uint64_t *extract_ns;
    uint64_t *files;
} cbm_profile_out_t;
void cbm_get_profile(cbm_profile_out_t out);
uint64_t cbm_get_lsp_ns(void);
uint64_t cbm_get_preprocess_ns(void);
uint64_t cbm_get_files_preprocessed(void);
void cbm_reset_profile(void);

// Toggle C/C++ preprocessor Macro-node extraction (#375). The pipeline enables
// it only for full/advanced index modes (it dominates extraction on macro-dense
// codebases). Default ON. Set before extraction; read-only during.
void cbm_set_macro_extraction(int enabled);
int cbm_macro_extraction_enabled(void);

// --- Internal helpers used by extractors ---

// Growable array push functions (arena-allocated, no individual free needed).
void cbm_defs_push(CBMDefArray *arr, CBMArena *a, CBMDefinition def);
void cbm_calls_push(CBMCallArray *arr, CBMArena *a, CBMCall call);
#ifdef CBM_ENABLE_TEST_SEAMS
void cbm_test_relocate_call(CBMArena *dst, const CBMArena *scratch, CBMCall *call);
// Test-only: source bytes this thread has read to locate and inspect regions
// for the #1071 macro-invocation check, cumulative (#1735).
uint64_t cbm_test_macro_line_scan_bytes(void);
// Count of reference nodes whose parent the unified walk could not supply, so
// usage extraction fell back to ts_node_parent (a descent from the root).
void cbm_usage_slow_parent_fallback_test_reset(void);
uint64_t cbm_usage_slow_parent_fallback_test_count(void);
#endif
void cbm_imports_push(CBMImportArray *arr, CBMArena *a, CBMImport imp);
/* True unless every import of `imports` that binds `local_name` is
 * annotation-only (cbm_import_binds_runtime_name), so also true when no import
 * names it: the rule for the builders that key IMPORTS edges by local name. */
bool cbm_imports_local_binds_runtime_name(const CBMImportArray *imports, const char *local_name);
/* True when `imports` records an annotation-only import (the LSP import map
 * then differs from the CALLS map and must be built separately). */
bool cbm_imports_have_type_only(const CBMImportArray *imports);
void cbm_usages_push(CBMUsageArray *arr, CBMArena *a, CBMUsage usage);
void cbm_throws_push(CBMThrowArray *arr, CBMArena *a, CBMThrow thr);
void cbm_rw_push(CBMRWArray *arr, CBMArena *a, CBMReadWrite rw);
void cbm_typerefs_push(CBMTypeRefArray *arr, CBMArena *a, CBMTypeRef tr);
void cbm_envaccess_push(CBMEnvAccessArray *arr, CBMArena *a, CBMEnvAccess ea);
void cbm_typeassign_push(CBMTypeAssignArray *arr, CBMArena *a, CBMTypeAssign ta);
#ifdef CBM_ENABLE_TEST_SEAMS
/* #1527 seam: how many of result's calls get a different innermost enclosing
 * Function/Method from the call-context sweep than from the reference
 * per-call scan (0 = identical), or -1 when the sweep could not allocate. */
int cbm_test_enclosing_sweep_mismatches(const CBMFileResult *result);
/* Work of building Go structs' embedded-type texts (field-list entries
 * visited plus spelling bytes): the growth test counts it (upstream
 * 05ef90bf). */
uint64_t cbm_extract_test_go_embedded_work(void);
#endif
void cbm_fieldtype_push(CBMFieldTypeArray *arr, CBMArena *a, CBMFieldType ft);
void cbm_stringref_push(CBMStringRefArray *arr, CBMArena *a, CBMStringRef sr);
void cbm_infrabinding_push(CBMInfraBindingArray *arr, CBMArena *a, CBMInfraBinding ib);
void cbm_impltrait_push(CBMImplTraitArray *arr, CBMArena *a, CBMImplTrait it);
void cbm_resolvedcall_push(CBMResolvedCallArray *arr, CBMArena *a, CBMResolvedCall rc);
void cbm_channels_push(CBMChannelArray *arr, CBMArena *a, CBMChannel ch);

// --- Sub-extractor entry points ---

void cbm_extract_definitions(CBMExtractCtx *ctx);
/* Internal companion for embedded-language trees that contribute definitions
 * to an existing host-file Module rather than minting a second Module. */
void cbm_extract_definitions_without_module(CBMExtractCtx *ctx);
// C-family source with each `\` CR LF line splice rewritten as space `\` LF so
// the grammars built on tree-sitter-c read it as they read the LF splice
// (#1546). Same length and line breaks as the input; returns `source` itself
// when there is no such splice. Defined in cbm.cpp.
const char *cbm_c_mask_crlf_splices(CBMArena *arena, const char *source, int source_len);
void cbm_extract_imports(CBMExtractCtx *ctx);
void cbm_extract_usages(CBMExtractCtx *ctx);
void cbm_extract_semantic(CBMExtractCtx *ctx);
void cbm_extract_type_refs(CBMExtractCtx *ctx);
void cbm_extract_env_accesses(CBMExtractCtx *ctx);
void cbm_extract_type_assigns(CBMExtractCtx *ctx);
void cbm_extract_channels(CBMExtractCtx *ctx);

/* GoogleTest test-case macros (TEST, TEST_F, TEST_P, TYPED_TEST, TYPED_TEST_P)
 * parse as function definitions named by the bare macro. In a C++/CUDA file
 * the definition is named <MACRO>_<Suite>_<Case> (#1266), and every place that
 * names the caller of a call in such a body names it through this one
 * function: the def walk, the call-scope walk (compute_func_qn),
 * cbm_enclosing_func_qn and the C/C++ engine (c_process_function).
 * `func_node` is the function_definition. NULL when `enabled` is false, `name`
 * is not one of the five macros, or the head carries no argument; the caller
 * keeps its own name then. */
char *cbm_cpp_test_macro_name(CBMArena *a, bool enabled, const char *name, TSNode func_node,
                              const char *source);
/* The `enabled` argument above for a file of `language`: C++ or CUDA. (Upstream
 * also gates on its configurable gtest preset, which the fork does not have.) */
bool cbm_cpp_test_macro_names_on(CBMLanguage language);
/* The preprocessed view reads a head after macro expansion and without its
 * comments, so it can spell a test differently from the raw view (a project
 * macro among the arguments, a project's own TEST macro). A top-level function
 * definition of that view whose first and last lines map to exactly one raw
 * test definition's span (CBMTestSpanMap), and the only top-level definition
 * of the view that does, is that test: its QN. Otherwise NULL and the caller
 * names the body as usual: a method of a local class, a function written on a
 * one-line test's line, two raw tests on one line. Used by the call scope, the
 * enclosing-function helper and the C/C++ engine, the three places that name
 * a caller. A binary search over the view's indexed definitions. */
const char *cbm_test_span_owner_qn(const CBMTestSpanMap *map, TSNode function);
/* Index the preprocessed view's top-level function definitions (directly in
 * the translation unit, or in namespace, extern-block, template and
 * conditional bodies; never inside a function or class body) that map onto a
 * raw test span, into map->view_defs (allocated in `a`). One pass over those
 * containers plus a binary search per definition. On allocation failure the
 * index stays empty and no body is named from a span. */
void cbm_test_span_index_view(CBMTestSpanMap *map, CBMArena *a, TSNode root);
/* Read the namespaces of a C++ file off its raw text; its scopes are QNs under
 * `module_qn`. Everything is allocated in `a`; NULL when that fails. */
const CBMNamespaceMap *cbm_cpp_namespace_map(CBMArena *a, const char *source, int source_len,
                                             const char *module_qn);
/* The namespaces around the start of `node`, NULL outside every one. `source`
 * and `view` belong to the node's own view: `view` is NULL for the raw text and
 * for one with the same bytes. */
const CBMNamespaceScope *cbm_cpp_namespace_at(const CBMNamespaceMap *map, TSNode node,
                                              const char *source, const CBMTestSpanMap *view);
/* Sort the raw view's recorded test spans for cbm_test_span_owner_qn. */
void cbm_test_spans_sort(CBMTestSpan *spans, int count);
#ifdef CBM_ENABLE_TEST_SEAMS
/* Steps of the test-span searches and the view index walk plus spans indexed,
 * since reset. */
void cbm_test_span_test_reset(void);
uint64_t cbm_test_span_test_work(void);
void cbm_test_span_test_count(uint64_t work);
#endif

// Single-pass unified extraction (replaces the 7 calls above except defs+imports).
void cbm_extract_unified(CBMExtractCtx *ctx);

// K8s / Kustomize semantic extractor (called when language is CBM_LANG_K8S or CBM_LANG_KUSTOMIZE).
void cbm_extract_k8s(CBMExtractCtx *ctx);

// --- Label predicates ---

// True when `label` names a TYPE-LIKE container definition — a node that can own
// methods/fields, be a base/embedded type, satisfy/declare an interface, and be a
// target of name→type resolution. The canonical set is:
//   Class, Struct, Interface, Enum, Type, Trait.
// Single source of truth for every type-resolution / registry-seeding /
// INHERITS·IMPLEMENTS / LSP-type-registrar consumer, so adding a new type-like
// label (e.g. "Struct" for Rust/Go/Swift/D structs) updates them all at once
// instead of scattering `|| strcmp(label,"Struct")==0` across the tree.
// `label` may be NULL (returns false). Defined in helpers.c.
bool cbm_label_is_type_like(const char *label);

// True for data-relation labels (Table, View — SQL DDL). Relations resolve as
// lineage targets only: registry members, but never type-like and never valid
// CALLS/THROWS/READS/WRITES targets. `label` may be NULL.
bool cbm_label_is_relation(const char *label);

// dbt lineage for Jinja-templated SQL models: emits a Model def plus one usage
// per ref()/source() call. No-op unless the file parses as SQL and actually
// contains a dbt builtin call. Defined in extract_dbt.cpp.
void cbm_extract_dbt(CBMExtractCtx *ctx);

// True for labels admitted to the cross-file name registry: Function, Method,
// every type-like container, Variable, Field, and the relation labels. Single
// source of truth for registry seeding, so the full, parallel and incremental
// pipelines never diverge. `label` may be NULL (returns false).
bool cbm_label_is_registry_symbol(const char *label);

#ifdef __cplusplus
}
#endif

#endif // CBM_H
