#include "extract_unified.h"
#include "arena.h" // cbm_arena_sprintf
#include "cbm.h"   // CBMExtractCtx
#include "helpers.h"
#include "lang_specs.h"      // CBMLangSpec, cbm_lang_spec, CBM_LANG_*
#include "tree_sitter/api.h" // TSNode, TSTreeCursor, ts_tree_cursor_*, ts_node_*
#include "foundation/constants.h"
#include "foundation/compat.h" // cbm_thread_cpu_time_ns
#include <stdlib.h>            // getenv, strtoul, malloc, realloc, free

enum { MAX_INFRA_BINDINGS = 8 };

/* The unified walk checks its CPU budget once every 1024 nodes. */
enum { WALK_BUDGET_CHECK_MASK = 1023 };

/* Starting depth capacity of the walk's ancestor chain; doubles as needed. */
enum { WALK_ANCESTORS_INITIAL = 256 };

#include <stdint.h> // uint32_t, uint8_t
#include <string.h>

// --- Python parameter bindings held live by the walk (upstream #1912) ---
//
// A bare Python call `run()` cannot honestly resolve to a project function by
// short name when `run` is bound as a parameter of an enclosing def or lambda:
// the parameter shadows any module-level `run` for the whole body. The walk
// carries that fact as a name -> active-count map, bound when the scope opens
// and unwound when its frame pops, so the guard in handle_calls is O(1).
// Every failure path answers "not bound", which can only ever cost a
// suppression -- never a true edge.

static uint32_t py_param_hash(CBMParamName name) {
    uint32_t h = 2166136261u; /* FNV-1a */
    for (uint32_t i = 0; i < name.len; i++) {
        h = (h ^ (unsigned char)name.ptr[i]) * 16777619u;
    }
    return h ? h : 1u; /* 0 marks an empty slot */
}

static CBMParamSlot *py_param_slot(const WalkState *state, CBMParamName name, uint32_t hash) {
    int mask = state->py_param_slot_capacity - 1;
    int i = (int)(hash & (uint32_t)mask);
    for (;;) {
        CBMParamSlot *slot = &state->py_param_slots[i];
        if (slot->hash == 0) {
            return slot; /* free slot -- caller decides whether to claim it */
        }
        if (slot->hash == hash && slot->name.len == name.len &&
            memcmp(slot->name.ptr, name.ptr, name.len) == 0) {
            return slot;
        }
        i = (i + 1) & mask;
    }
}

static bool py_param_grow(CBMArena *arena, WalkState *state) {
    int new_capacity = state->py_param_slot_capacity * PAIR_LEN;
    if (new_capacity <= state->py_param_slot_capacity) {
        return false;
    }
    auto *grown =
        (CBMParamSlot *)cbm_arena_alloc(arena, (size_t)new_capacity * sizeof(CBMParamSlot));
    if (!grown) {
        return false;
    }
    memset(grown, 0, (size_t)new_capacity * sizeof(CBMParamSlot));
    CBMParamSlot *old = state->py_param_slots;
    int old_capacity = state->py_param_slot_capacity;
    state->py_param_slots = grown;
    state->py_param_slot_capacity = new_capacity;
    for (int i = 0; i < old_capacity; i++) {
        if (old[i].hash != 0) {
            *py_param_slot(state, old[i].name, old[i].hash) = old[i];
        }
    }
    return true;
}

static bool py_param_stack_reserve(CBMArena *arena, WalkState *state) {
    if (state->py_param_stack_count < state->py_param_stack_capacity) {
        return true;
    }
    int new_capacity = state->py_param_stack_capacity * PAIR_LEN;
    if (new_capacity <= state->py_param_stack_capacity) {
        return false;
    }
    auto *grown =
        (CBMParamName *)cbm_arena_alloc(arena, (size_t)new_capacity * sizeof(CBMParamName));
    if (!grown) {
        return false;
    }
    memcpy(grown, state->py_param_stack,
           (size_t)state->py_param_stack_count * sizeof(CBMParamName));
    state->py_param_stack = grown;
    state->py_param_stack_capacity = new_capacity;
    return true;
}

/* Bind one parameter name for the lifetime of the frame currently on top. */
static void py_param_bind(CBMArena *arena, WalkState *state, CBMParamName name) {
    if (state->py_param_tracking_failed || name.len == 0) {
        return;
    }
    /* Grow before inserting: the probe must always find a free slot, and a table
     * above ~70% load degrades toward linear probing. */
    if ((state->py_param_slot_used + 1) * 10 >= state->py_param_slot_capacity * 7 &&
        !py_param_grow(arena, state)) {
        state->py_param_tracking_failed = true;
        return;
    }
    if (!py_param_stack_reserve(arena, state)) {
        state->py_param_tracking_failed = true;
        return;
    }
    uint32_t hash = py_param_hash(name);
    CBMParamSlot *slot = py_param_slot(state, name, hash);
    /* slot->name keeps the FIRST binder's span; any equal span compares the same. */
    if (slot->hash == 0) {
        slot->hash = hash;
        slot->name = name;
        slot->count = 0;
        state->py_param_slot_used++;
    }
    slot->count++;
    state->py_param_stack[state->py_param_stack_count++] = name;
}

/* Unwind to a frame's entry height, undoing exactly what that frame bound. */
static void py_param_unwind_to(WalkState *state, int base) {
    if (state->py_param_tracking_failed) {
        return;
    }
    while (state->py_param_stack_count > base) {
        CBMParamName name = state->py_param_stack[--state->py_param_stack_count];
        CBMParamSlot *slot = py_param_slot(state, name, py_param_hash(name));
        if (slot->hash != 0 && slot->count > 0) {
            slot->count--;
        }
    }
}

bool cbm_walk_python_param_is_bound(const WalkState *state, const char *name, uint32_t len) {
    if (!state || state->py_param_slot_used == 0 || state->py_param_tracking_failed || !name ||
        len == 0) {
        return false;
    }
    CBMParamName span = {name, len};
    const CBMParamSlot *slot = py_param_slot(state, span, py_param_hash(span));
    return slot->hash != 0 && slot->count > 0;
}

// --- Scope stack management ---

static void push_scope(WalkState *state, uint8_t kind, uint32_t depth, const char *qn) {
    if (state->scope_top >= MAX_SCOPES) {
        return;
    }
    state->scopes[state->scope_top].kind = kind;
    state->scopes[state->scope_top].depth = depth;
    state->scopes[state->scope_top].qn = qn;
    state->scopes[state->scope_top].prev_py_param_stack_count = state->py_param_stack_count;
    state->scopes[state->scope_top].until = UINT32_MAX;
    state->scope_top++;
}

// Pop scopes that we've ascended out of (depth >= current cursor depth).
static void pop_expired_scopes(WalkState *state, uint32_t cur_depth) {
    while (state->scope_top > 0 && state->scopes[state->scope_top - SKIP_ONE].depth >= cur_depth) {
        state->scope_top--;
        py_param_unwind_to(state, state->scopes[state->scope_top].prev_py_param_stack_count);
    }
}

/* The identifier a Python parameter node binds. Handles the bare, typed,
 * defaulted, keyword-only, *args and **kwargs shapes; the bare `*` separator
 * binds nothing and yields an empty span. */
static CBMParamName py_parameter_name(const char *source, TSNode param) {
    CBMParamName none = {NULL, 0};
    if (ts_node_is_null(param)) {
        return none;
    }
    TSNode ident = param;
    if (strcmp(ts_node_type(param), "identifier") != 0) {
        ident = ts_node_child_by_field_name(param, TS_FIELD("name"));
        if (ts_node_is_null(ident) || strcmp(ts_node_type(ident), "identifier") != 0) {
            /* `*args` / `**kwargs`, and any typed shape without a `name` field:
             * the bound identifier is the first named child. */
            ident = ts_node_named_child(param, 0);
            if (ts_node_is_null(ident) || strcmp(ts_node_type(ident), "identifier") != 0) {
                return none;
            }
        }
    }
    uint32_t start = ts_node_start_byte(ident);
    uint32_t end = ts_node_end_byte(ident);
    if (end <= start) {
        return none;
    }
    CBMParamName span = {source + start, end - start};
    return span;
}

/* Bind a Python def's or lambda's parameters into a frame opened for THIS node,
 * so pop_expired_scopes unwinds them exactly when the node's subtree closes.
 * Called after every other push in push_boundary_scopes. A lambda opens no
 * function scope here (py_func_types is function_definition only), so it gets a
 * dedicated SCOPE_PARAMS frame; recompute_state ignores that kind. If the scope
 * stack is full no frame can own the bindings, so none are made -- a lost
 * suppression, never a binding that outlives its scope. */
static void py_bind_scope_parameters(CBMExtractCtx *ctx, TSNode node, WalkState *state,
                                     uint32_t depth) {
    if (ctx->language != CBM_LANG_PYTHON) {
        return;
    }
    const char *kind = ts_node_type(node);
    if (strcmp(kind, "function_definition") != 0 && strcmp(kind, "lambda") != 0) {
        return;
    }
    TSNode params = ts_node_child_by_field_name(node, TS_FIELD("parameters"));
    if (ts_node_is_null(params)) {
        return;
    }
    if (state->scope_top == 0 || state->scopes[state->scope_top - SKIP_ONE].depth != depth) {
        push_scope(state, SCOPE_PARAMS, depth, NULL);
        if (state->scope_top == 0 || state->scopes[state->scope_top - SKIP_ONE].depth != depth) {
            return;
        }
    }
    /* The map lives only as long as this walk, so its growth is scratch. */
    CBMArena *arena = ctx->scratch ? ctx->scratch : ctx->arena;
    uint32_t count = ts_node_named_child_count(params);
    for (uint32_t i = 0; i < count; i++) {
        py_param_bind(arena, state, py_parameter_name(ctx->source, ts_node_named_child(params, i)));
    }
}

/* ── AMD dependency bindings (#1128, upstream 34c64bf8) ───────────────────
 * `define(['axios', './util'], function (axios, util) {...})` and
 * `require([...], function (...) {...})` bind each factory parameter to the
 * module at the same position of the dependency array. That binding is local
 * to the factory and is not an import of the file (it mints no IMPORTS edge),
 * so it rides the walk like the Python parameters above: the loader call notes
 * the factory it passes, and when the walk opens that factory's frame its
 * dependency parameters are bound into the same per-frame map and unwound with
 * the frame. A JS/TS walk binds nothing else there. O(1) per node and no
 * ancestor walk. */
enum { AMD_LOADER_MAX_ARGS = 3 }; /* define(id?, dependencies?, factory) */

static bool amd_js_walk(CBMLanguage lang) {
    return lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX;
}

static bool amd_node_text_is(const CBMExtractCtx *ctx, TSNode node, const char *text) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    size_t len = strlen(text);
    return end >= start && (size_t)(end - start) == len && end <= (uint32_t)ctx->source_len &&
           memcmp(ctx->source + start, text, len) == 0;
}

static bool amd_factory_kind(const char *kind) {
    return strcmp(kind, "function_expression") == 0 || strcmp(kind, "function") == 0 ||
           strcmp(kind, "arrow_function") == 0;
}

/* At a loader call `define(...)` / `require(...)` / `requirejs(...)` with a
 * dependency array followed by an inline factory, note that factory. */
static void amd_note_factory(const CBMExtractCtx *ctx, TSNode node, WalkState *state) {
    if (strcmp(ts_node_type(node), "call_expression") != 0) {
        return;
    }
    TSNode fn = ts_node_child_by_field_name(node, TS_FIELD("function"));
    if (ts_node_is_null(fn) || strcmp(ts_node_type(fn), "identifier") != 0 ||
        !(amd_node_text_is(ctx, fn, "define") || amd_node_text_is(ctx, fn, "require") ||
          amd_node_text_is(ctx, fn, "requirejs"))) {
        return;
    }
    TSNode args = ts_node_child_by_field_name(node, TS_FIELD("arguments"));
    uint32_t count = ts_node_is_null(args) ? 0 : ts_node_named_child_count(args);
    if (count == 0 || count > AMD_LOADER_MAX_ARGS) {
        return; /* not the loader's signature */
    }
    TSNode deps = {};
    for (uint32_t i = 0; i < count; i++) {
        TSNode arg = ts_node_named_child(args, i);
        const char *kind = ts_node_type(arg);
        if (strcmp(kind, "array") == 0) {
            deps = arg;
        } else if (amd_factory_kind(kind) && !ts_node_is_null(deps)) {
            state->amd_factory_start_byte = ts_node_start_byte(arg);
            state->amd_factory_end_byte = ts_node_end_byte(arg);
            state->amd_dependencies = deps;
            return;
        }
    }
}

/* `require`, `exports` and `module` are the CommonJS-wrapper pseudo
 * dependencies: `exports` and `module` are THIS module, so their parameters
 * stay unbound. */
static bool amd_pseudo_dependency(const CBMExtractCtx *ctx, TSNode dep) {
    static const char *const pseudo[] = {"'require'",   "\"require\"", "'exports'",
                                         "\"exports\"", "'module'",    "\"module\""};
    for (size_t i = 0; i < sizeof(pseudo) / sizeof(pseudo[0]); i++) {
        if (amd_node_text_is(ctx, dep, pseudo[i])) {
            return true;
        }
    }
    return false;
}

/* The identifier a JS/TS factory parameter binds, as a span; empty for a
 * destructuring or rest pattern (those bind no dependency module as a whole). */
static CBMParamName amd_parameter_name(const CBMExtractCtx *ctx, TSNode param) {
    CBMParamName none = {NULL, 0};
    const char *kind = ts_node_type(param);
    TSNode ident = param;
    if (strcmp(kind, "required_parameter") == 0 || strcmp(kind, "optional_parameter") == 0) {
        ident = ts_node_child_by_field_name(param, TS_FIELD("pattern"));
    } else if (strcmp(kind, "assignment_pattern") == 0) {
        ident = ts_node_child_by_field_name(param, TS_FIELD("left"));
    }
    if (ts_node_is_null(ident) || strcmp(ts_node_type(ident), "identifier") != 0) {
        return none;
    }
    uint32_t start = ts_node_start_byte(ident);
    uint32_t end = ts_node_end_byte(ident);
    if (end <= start) {
        return none;
    }
    CBMParamName span = {ctx->source + start, end - start};
    return span;
}

/* Step a cursor to the next named, non-comment sibling; false at the end. The
 * first call must pass `first` = true to enter the children. Cursor steps are
 * O(1), so pairing a dependency list with a parameter list stays linear. */
static bool amd_next_item(TSTreeCursor *cursor, bool first) {
    bool moved =
        first ? ts_tree_cursor_goto_first_child(cursor) : ts_tree_cursor_goto_next_sibling(cursor);
    while (moved) {
        TSNode node = ts_tree_cursor_current_node(cursor);
        if (ts_node_is_named(node) && strcmp(ts_node_type(node), "comment") != 0) {
            return true;
        }
        moved = ts_tree_cursor_goto_next_sibling(cursor);
    }
    return false;
}

/* When the walk opens the noted factory (pushed at `depth`), bind each
 * parameter whose dependency is a module string into a frame owned by the
 * factory, so pop_expired_scopes unwinds them when its subtree closes. */
static void amd_bind_factory_parameters(CBMExtractCtx *ctx, TSNode node, WalkState *state,
                                        uint32_t depth) {
    if (state->amd_factory_end_byte == 0 ||
        ts_node_start_byte(node) != state->amd_factory_start_byte ||
        ts_node_end_byte(node) != state->amd_factory_end_byte ||
        !amd_factory_kind(ts_node_type(node))) {
        return;
    }
    TSNode deps = state->amd_dependencies;
    state->amd_factory_start_byte = 0;
    state->amd_factory_end_byte = 0;
    state->amd_dependencies = TSNode{};
    TSNode single = ts_node_child_by_field_name(node, TS_FIELD("parameter")); /* `dep => ...` */
    TSNode params = ts_node_child_by_field_name(node, TS_FIELD("parameters"));
    if (ts_node_is_null(single) && ts_node_is_null(params)) {
        return;
    }
    if (state->scope_top == 0 || state->scopes[state->scope_top - SKIP_ONE].depth != depth) {
        push_scope(state, SCOPE_PARAMS, depth, NULL);
        if (state->scope_top == 0 || state->scopes[state->scope_top - SKIP_ONE].depth != depth) {
            return; /* scope stack full: no frame can own the bindings */
        }
    }
    CBMArena *arena = ctx->scratch ? ctx->scratch : ctx->arena;
    TSTreeCursor dep_cursor = ts_tree_cursor_new(deps);
    TSTreeCursor param_cursor = ts_tree_cursor_new(ts_node_is_null(single) ? params : node);
    bool have_dep = amd_next_item(&dep_cursor, true);
    bool have_param = ts_node_is_null(single) ? amd_next_item(&param_cursor, true) : true;
    while (have_dep && have_param) {
        TSNode dep = ts_tree_cursor_current_node(&dep_cursor);
        TSNode param =
            ts_node_is_null(single) ? ts_tree_cursor_current_node(&param_cursor) : single;
        if (strcmp(ts_node_type(dep), "string") == 0 && !amd_pseudo_dependency(ctx, dep)) {
            py_param_bind(arena, state, amd_parameter_name(ctx, param));
        }
        have_dep = amd_next_item(&dep_cursor, false);
        have_param = ts_node_is_null(single) && amd_next_item(&param_cursor, false);
    }
    ts_tree_cursor_delete(&dep_cursor);
    ts_tree_cursor_delete(&param_cursor);
}

static void amd_track_bindings(CBMExtractCtx *ctx, TSNode node, WalkState *state, uint32_t depth) {
    if (!amd_js_walk(ctx->language)) {
        return;
    }
    amd_bind_factory_parameters(ctx, node, state, depth);
    amd_note_factory(ctx, node, state);
}

bool cbm_walk_amd_dependency_binds(const CBMExtractCtx *ctx, const WalkState *state, TSNode ident) {
    if (!ctx || !state || !amd_js_walk(ctx->language) || state->py_param_stack_count == 0 ||
        ts_node_is_null(ident) || strcmp(ts_node_type(ident), "identifier") != 0) {
        return false;
    }
    uint32_t start = ts_node_start_byte(ident);
    uint32_t end = ts_node_end_byte(ident);
    return end > start && cbm_walk_python_param_is_bound(state, ctx->source + start, end - start);
}

/* ── JS/TS lexical bindings (#1355, upstream 81b441e0 and 109bc0cc) ────────
 *
 * `setOpen()` in a function that holds `const [open, setOpen] = useState()` is that
 * local, never a `setOpen` of another file. The walk records every function-level
 * binding, and every bare call and JSX tag with the scope it stands in; the calls are
 * answered when the walk is over, because a binding holds in its whole scope, also
 * above its declaration.
 *
 * The nearest scope that binds the name decides, and only a binding that cannot be the
 * project definition of that name flags the call:
 *
 *   a value     a parameter, `const [x] =`, `for (const x of ..)`, `catch (x)`, and
 *               `const x = <a call, literal, object, array or new>`
 *   may be one  a function or class, `const x = y` / `y.x` / `(..) => ..`, and the
 *               names taken out of an object: `{ removeItem }` = useStore() names
 *               the function `removeItem` more often than not
 *
 * A module-level binding is no evidence. Failure (memory, nesting) flags nothing. */
enum {
    JS_BIND_INITIAL = 32,
    JS_BIND_MAX_PATTERN_DEPTH = 16, /* `[[[x]]]` */
    JS_BIND_MAX_SCOPE_HOPS = 512,   /* keeps deep nesting linear */
    JS_BIND_FILTER_BITS = 4096,
    JS_BIND_WORD_BITS = 64,
};

typedef struct {
    int parent; /* -1 = the module */
    uint32_t depth;
    bool is_function;
} JsScope;

typedef struct {
    CBMParamName name;
    uint32_t hash;
    int scope;
    bool maybe_definition;
} JsBinding;

typedef struct {
    CBMParamName name;
    int scope;
    int call; /* index in result->calls */
} JsBareCall;

template <typename T> struct JsList {
    T *items;
    int count;
    int cap;
};

typedef struct {
    JsList<JsScope> scopes;
    JsList<JsBinding> bindings;
    JsList<JsBareCall> calls;
    int current; /* innermost open scope, -1 = the module */
    bool enabled;
} JsBindings;

template <typename T> static bool js_push(JsList<T> *list, const T &item) {
    if (list->count == list->cap) {
        if (list->cap > INT32_MAX / (int)(PAIR_LEN * sizeof(T))) {
            return false;
        }
        int cap = JS_BIND_INITIAL;
        if (list->cap > 0) {
            cap = list->cap * PAIR_LEN;
        }
        T *grown = (T *)realloc(list->items, (size_t)cap * sizeof(T));
        if (!grown) {
            return false;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->count++] = item;
    return true;
}

static bool js_kind_in(const char *kind, const char *const *kinds, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(kind, kinds[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void js_open_scope(JsBindings *b, uint32_t depth, bool is_function) {
    JsScope scope = {b->current, depth, is_function};
    if (js_push(&b->scopes, scope)) {
        b->current = b->scopes.count - SKIP_ONE;
    } else {
        b->enabled = false;
    }
}

static CBMParamName js_name_span(const CBMExtractCtx *ctx, TSNode node) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    CBMParamName span = {ctx->source + start, end > start ? end - start : 0};
    return span;
}

static void js_bind(const CBMExtractCtx *ctx, JsBindings *b, TSNode name, int scope,
                    bool maybe_definition) {
    if (scope < 0) {
        return; /* module level */
    }
    JsBinding binding = {js_name_span(ctx, name), 0, scope, maybe_definition};
    binding.hash = py_param_hash(binding.name);
    if (binding.name.len > 0 && !js_push(&b->bindings, binding)) {
        b->enabled = false;
    }
}

/* Bind the names of a parameter or declarator pattern. `renamed_maybe`: may the name in
 * `{ exported: name }` be a definition? Not for a parameter. */
static void js_bind_pattern(const CBMExtractCtx *ctx, JsBindings *b, TSNode pattern, int scope,
                            bool maybe_definition, bool renamed_maybe, int nesting) {
    if (ts_node_is_null(pattern) || nesting > JS_BIND_MAX_PATTERN_DEPTH || scope < 0) {
        return;
    }
    const char *kind = ts_node_type(pattern);
    if (strcmp(kind, "identifier") == 0) {
        js_bind(ctx, b, pattern, scope, maybe_definition);
        return;
    }
    if (strcmp(kind, "shorthand_property_identifier_pattern") == 0) {
        js_bind(ctx, b, pattern, scope, true);
        return;
    }
    if (strcmp(kind, "required_parameter") == 0 || strcmp(kind, "optional_parameter") == 0) {
        js_bind_pattern(ctx, b, ts_node_child_by_field_name(pattern, TS_FIELD("pattern")), scope,
                        maybe_definition, renamed_maybe, nesting + 1);
        return;
    }
    if (strcmp(kind, "assignment_pattern") == 0 || strcmp(kind, "object_assignment_pattern") == 0) {
        js_bind_pattern(ctx, b, ts_node_child_by_field_name(pattern, TS_FIELD("left")), scope,
                        maybe_definition, renamed_maybe, nesting + 1);
        return;
    }
    if (strcmp(kind, "pair_pattern") == 0) {
        js_bind_pattern(ctx, b, ts_node_child_by_field_name(pattern, TS_FIELD("value")), scope,
                        renamed_maybe, renamed_maybe, nesting + 1);
        return;
    }
    bool is_array = strcmp(kind, "array_pattern") == 0;
    if (!is_array && strcmp(kind, "object_pattern") != 0 && strcmp(kind, "rest_pattern") != 0) {
        return;
    }
    TSTreeCursor cursor = ts_tree_cursor_new(pattern);
    for (bool more = ts_tree_cursor_goto_first_child(&cursor); more;
         more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode child = ts_tree_cursor_current_node(&cursor);
        if (ts_node_is_named(child)) {
            js_bind_pattern(ctx, b, child, scope, maybe_definition && !is_array, renamed_maybe,
                            nesting + 1);
        }
    }
    ts_tree_cursor_delete(&cursor);
}

/* Does this initializer clearly make a value, so that the variable is no name for a
 * definition? `require('./x')` binds a module and `f.bind(..)` is `f`. */
static bool js_makes_value(const CBMExtractCtx *ctx, TSNode value) {
    static const char *const kinds[] = {
        "new_expression", "string",    "template_string", "number", "true", "false",
        "null",           "undefined", "regex",           "object", "array"};
    if (ts_node_is_null(value)) {
        return false;
    }
    const char *kind = ts_node_type(value);
    if (strcmp(kind, "call_expression") != 0) {
        return js_kind_in(kind, kinds, sizeof(kinds) / sizeof(kinds[0]));
    }
    TSNode fn = ts_node_child_by_field_name(value, TS_FIELD("function"));
    if (ts_node_is_null(fn)) {
        return false;
    }
    const char *fk = ts_node_type(fn);
    if (strcmp(fk, "member_expression") == 0) {
        TSNode member = ts_node_child_by_field_name(fn, TS_FIELD("property"));
        return ts_node_is_null(member) || !amd_node_text_is(ctx, member, "bind");
    }
    return strcmp(fk, "import") != 0 && !amd_node_text_is(ctx, fn, "require");
}

/* The scope of a `var`: the function around the current scope, or the module. */
static int js_function_scope(const JsBindings *b) {
    int scope = b->current;
    for (int hops = 0; scope >= 0 && !b->scopes.items[scope].is_function; hops++) {
        if (hops == JS_BIND_MAX_SCOPE_HOPS) {
            return -1;
        }
        scope = b->scopes.items[scope].parent;
    }
    return scope;
}

/* Bind what a function binds inside itself, in the scope just opened for it. */
static void js_bind_function(const CBMExtractCtx *ctx, JsBindings *b, TSNode node,
                             const WalkState *state) {
    /* The factory of an AMD define(): its parameters are the modules it names. */
    bool maybe_definition = state->amd_factory_end_byte != 0 &&
                            ts_node_start_byte(node) == state->amd_factory_start_byte &&
                            ts_node_end_byte(node) == state->amd_factory_end_byte;
    js_bind_pattern(ctx, b, ts_node_child_by_field_name(node, TS_FIELD("parameter")), b->current,
                    maybe_definition, maybe_definition, 0);
    TSNode params = ts_node_child_by_field_name(node, TS_FIELD("parameters"));
    if (ts_node_is_null(params)) {
        return;
    }
    TSTreeCursor cursor = ts_tree_cursor_new(params);
    for (bool more = ts_tree_cursor_goto_first_child(&cursor); more;
         more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode param = ts_tree_cursor_current_node(&cursor);
        if (ts_node_is_named(param)) {
            js_bind_pattern(ctx, b, param, b->current, maybe_definition, maybe_definition, 0);
        }
    }
    ts_tree_cursor_delete(&cursor);
}

/* Record the bare calls and JSX tags handle_calls made of `node`. */
static void js_note_calls(const CBMExtractCtx *ctx, JsBindings *b, TSNode node, int first_call) {
    if (b->current < 0) {
        return;
    }
    static const char *const fields[] = {"function", "constructor", "name"};
    TSNode name = {};
    for (const char *field : fields) {
        if (ts_node_is_null(name)) {
            name = ts_node_child_by_field_name(node, field, (uint32_t)strlen(field));
        }
    }
    if (ts_node_is_null(name) || strcmp(ts_node_type(name), "identifier") != 0) {
        return;
    }
    CBMParamName span = js_name_span(ctx, name);
    for (int i = first_call; i < ctx->result->calls.count; i++) {
        const char *callee = ctx->result->calls.items[i].callee_name;
        if (callee && strlen(callee) == span.len && memcmp(callee, span.ptr, span.len) == 0) {
            JsBareCall call = {span, b->current, i};
            if (!js_push(&b->calls, call)) {
                b->enabled = false;
            }
        }
    }
}

static void js_track_bindings(const CBMExtractCtx *ctx, JsBindings *b, TSNode node,
                              const WalkState *state, uint32_t depth, int first_call) {
    static const char *const functions[] = {
        "function_declaration", "function_expression", "generator_function_declaration",
        "generator_function",   "arrow_function",      "method_definition"};
    static const char *const blocks[] = {"statement_block", "for_statement", "for_in_statement",
                                         "switch_body",     "catch_clause",  "class_static_block"};
    if (!b->enabled) {
        return;
    }
    while (b->current >= 0 && b->scopes.items[b->current].depth >= depth) {
        b->current = b->scopes.items[b->current].parent;
    }
    if (!ts_node_is_named(node)) {
        return;
    }
    if (ctx->result->calls.count > first_call) {
        js_note_calls(ctx, b, node, first_call);
    }
    const char *kind = ts_node_type(node);
    if (js_kind_in(kind, functions, sizeof(functions) / sizeof(functions[0]))) {
        TSNode name = ts_node_child_by_field_name(node, TS_FIELD("name"));
        bool declares = strstr(kind, "declaration") != NULL;
        if (declares && !ts_node_is_null(name)) {
            js_bind(ctx, b, name, b->current, true);
        }
        js_open_scope(b, depth, true);
        if (!b->enabled) {
            return;
        }
        if (!declares && !ts_node_is_null(name) && strcmp(ts_node_type(name), "identifier") == 0) {
            js_bind(ctx, b, name, b->current, true); /* `function run() { run(); }` */
        }
        js_bind_function(ctx, b, node, state);
    } else if (js_kind_in(kind, blocks, sizeof(blocks) / sizeof(blocks[0]))) {
        js_open_scope(b, depth, false);
        if (!b->enabled) {
            return;
        }
        if (strcmp(kind, "catch_clause") == 0) {
            js_bind_pattern(ctx, b, ts_node_child_by_field_name(node, TS_FIELD("parameter")),
                            b->current, false, false, 0);
        } else if (strcmp(kind, "for_in_statement") == 0) {
            TSNode declared = ts_node_child_by_field_name(node, TS_FIELD("kind"));
            if (!ts_node_is_null(declared)) {
                bool is_var = strcmp(ts_node_type(declared), "var") == 0;
                js_bind_pattern(ctx, b, ts_node_child_by_field_name(node, TS_FIELD("left")),
                                is_var ? js_function_scope(b) : b->current, false, true, 0);
            }
        }
    } else if (strcmp(kind, "class_declaration") == 0) {
        TSNode name = ts_node_child_by_field_name(node, TS_FIELD("name"));
        if (!ts_node_is_null(name)) {
            js_bind(ctx, b, name, b->current, true);
        }
    } else if (strcmp(kind, "variable_declarator") == 0 && b->current >= 0) {
        if (!state->parent_known) {
            b->enabled = false;
            return;
        }
        bool is_var = strcmp(ts_node_type(state->parent), "variable_declaration") == 0;
        TSNode value = ts_node_child_by_field_name(node, TS_FIELD("value"));
        js_bind_pattern(ctx, b, ts_node_child_by_field_name(node, TS_FIELD("name")),
                        is_var ? js_function_scope(b) : b->current, !js_makes_value(ctx, value),
                        true, 0);
    }
}

/* The slot of (scope, name) in a table of binding indexes + 1 (0 = empty). */
static uint32_t js_binding_slot(const JsBindings *b, const int *table, uint32_t mask,
                                CBMParamName name, uint32_t hash, int scope) {
    uint32_t at = (hash ^ ((uint32_t)scope * 2654435761u)) & mask;
    for (; table[at] != 0; at = (at + 1) & mask) {
        const JsBinding *have = &b->bindings.items[table[at] - SKIP_ONE];
        if (have->scope == scope && have->hash == hash && have->name.len == name.len &&
            memcmp(have->name.ptr, name.ptr, name.len) == 0) {
            break;
        }
    }
    return at;
}

/* Flag the recorded calls whose nearest binding is a value. */
static void js_flag_local_calls(CBMExtractCtx *ctx, const JsBindings *b) {
    if (!b->enabled || b->calls.count == 0 || b->bindings.count == 0) {
        return;
    }
    size_t cap = JS_BIND_INITIAL;
    while (cap < (size_t)b->bindings.count * PAIR_LEN) {
        cap *= PAIR_LEN;
    }
    int *table = (int *)calloc(cap, sizeof(*table));
    if (!table) {
        return;
    }
    uint32_t mask = (uint32_t)(cap - SKIP_ONE);
    /* Most called names are bound nowhere in the file: a bit per hash says so. */
    uint64_t seen[JS_BIND_FILTER_BITS / JS_BIND_WORD_BITS] = {0};
    for (int i = 0; i < b->bindings.count; i++) {
        JsBinding *binding = &b->bindings.items[i];
        uint32_t at = js_binding_slot(b, table, mask, binding->name, binding->hash, binding->scope);
        if (table[at] == 0) {
            table[at] = i + SKIP_ONE;
        } else if (binding->maybe_definition) {
            b->bindings.items[table[at] - SKIP_ONE].maybe_definition = true;
        }
        uint32_t bit = binding->hash % JS_BIND_FILTER_BITS;
        seen[bit / JS_BIND_WORD_BITS] |= (uint64_t)1 << (bit % JS_BIND_WORD_BITS);
    }
    for (int i = 0; i < b->calls.count; i++) {
        const JsBareCall *call = &b->calls.items[i];
        uint32_t hash = py_param_hash(call->name);
        uint32_t bit = hash % JS_BIND_FILTER_BITS;
        if (((seen[bit / JS_BIND_WORD_BITS] >> (bit % JS_BIND_WORD_BITS)) & 1U) == 0) {
            continue;
        }
        int scope = call->scope;
        for (int hops = 0; scope >= 0 && hops < JS_BIND_MAX_SCOPE_HOPS; hops++) {
            int found = table[js_binding_slot(b, table, mask, call->name, hash, scope)];
            if (found != 0) {
                ctx->result->calls.items[call->call].callee_is_locally_bound =
                    !b->bindings.items[found - SKIP_ONE].maybe_definition;
                break;
            }
            scope = b->scopes.items[scope].parent;
        }
    }
    free(table);
}

static void js_bindings_free(JsBindings *b) {
    free(b->scopes.items);
    free(b->bindings.items);
    free(b->calls.items);
}

// Recompute state flags from the current scope stack, for the node at byte `pos`.
static void recompute_state(WalkState *state, const char *module_qn, uint32_t pos) {
    state->enclosing_func_qn = module_qn;
    state->enclosing_class_qn = NULL;
    state->inside_call = false;
    state->inside_import = false;
    state->loop_depth = 0;
    state->branch_depth = 0;

    for (int i = 0; i < state->scope_top; i++) {
        switch (state->scopes[i].kind) {
        case SCOPE_FUNC:
            state->enclosing_func_qn = state->scopes[i].qn;
            break;
        case SCOPE_CLASS:
            if (pos < state->scopes[i].until) {
                state->enclosing_class_qn = state->scopes[i].qn;
            }
            break;
        case SCOPE_CALL:
            state->inside_call = true;
            break;
        case SCOPE_IMPORT:
            state->inside_import = true;
            break;
        case SCOPE_LOOP:
            state->loop_depth++;
            break;
        case SCOPE_BRANCH:
            state->branch_depth++;
            break;
        default:
            break;
        }
    }
}

// Try to resolve Wolfram function QN from set_delayed_top/set_top/set_delayed/set LHS.
static const char *compute_wolfram_func_qn(CBMExtractCtx *ctx, TSNode node) {
    const char *nk = ts_node_type(node);
    if (strcmp(nk, "set_delayed_top") != 0 && strcmp(nk, "set_top") != 0 &&
        strcmp(nk, "set_delayed") != 0 && strcmp(nk, "set") != 0) {
        return NULL; // not a Wolfram set node — signal caller to continue
    }
    if (ts_node_named_child_count(node) > 0) {
        TSNode lhs = ts_node_named_child(node, 0);
        if (strcmp(ts_node_type(lhs), "apply") == 0 && ts_node_named_child_count(lhs) > 0) {
            TSNode head = ts_node_named_child(lhs, 0);
            if (strcmp(ts_node_type(head), "user_symbol") == 0) {
                char *name = cbm_node_text(ctx->arena, head, ctx->source);
                if (name && name[0]) {
                    return cbm_fqn_compute(ctx->arena, ctx->project, ctx->rel_path, name);
                }
            }
        }
    }
    return NULL;
}

/* True for a Lisp def-form head symbol (defn/define/...). Mirrors
 * lisp_is_def_head() in extract_defs.c so the scope-stack walk pushes a
 * SCOPE_FUNC only for actual definitions, never for a plain call list such as
 * `(add x 1)` — otherwise every parenthesized form would shadow the enclosing
 * def and the in-body call would mis-source. */
static bool lisp_head_is_def(const char *t) {
    if (!t) {
        return false;
    }
    static const char *heads[] = {"defn",
                                  "defn-",
                                  "def",
                                  "defmacro",
                                  "defmulti",
                                  "defmethod",
                                  "defprotocol",
                                  "defrecord",
                                  "deftype",
                                  "definterface",
                                  "defonce",
                                  "define",
                                  "define-syntax",
                                  "define-values",
                                  "define-syntax-rule",
                                  "define-struct",
                                  "define-record-type",
                                  "define/contract",
                                  "struct",
                                  NULL};
    for (int i = 0; heads[i]; i++) {
        if (strcmp(t, heads[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Resolve a Lisp (Clojure/Scheme/Racket) def-form's QN for scope tracking.
 * The def node is a list/list_lit whose head names the def kind and whose
 * second element is the name (a bare symbol) or a (name args...) nested list.
 * Returns NULL for any non-def list (calls, vectors of args, the +/- body
 * forms, ...), so push_boundary_scopes pushes no scope for them. Mirrors
 * extract_lisp_def() in extract_defs.c. */
static const char *compute_lisp_func_qn(CBMExtractCtx *ctx, TSNode node) {
    if (ts_node_named_child_count(node) < 2) {
        return NULL;
    }
    char *head = cbm_node_text(ctx->arena, ts_node_named_child(node, 0), ctx->source);
    if (!lisp_head_is_def(head)) {
        return NULL;
    }
    TSNode target = ts_node_named_child(node, 1);
    const char *tk = ts_node_type(target);
    TSNode name_node = target;
    /* (define (foo args) ...) — the name is the head symbol of the nested list. */
    if ((strcmp(tk, "list") == 0 || strcmp(tk, "list_lit") == 0) &&
        ts_node_named_child_count(target) > 0) {
        name_node = ts_node_named_child(target, 0);
    }
    if (ts_node_is_null(name_node)) {
        return NULL;
    }
    char *name = cbm_node_text(ctx->arena, name_node, ctx->source);
    if (!name || !name[0]) {
        return NULL;
    }
    return cbm_fqn_compute(ctx->arena, ctx->project, ctx->rel_path, name);
}

/* Resolve an Elixir def/defp/defmacro's QN for scope tracking. The def is a
 * `call` node whose target (first child) is the def macro and whose first
 * argument is either the function head call `name(args)` or a bare identifier
 * (zero-arg). Returns NULL for a non-def `call` (e.g. the in-body `add(x,1)`
 * call, whose target is not a def macro) so only defs push a scope. Mirrors
 * extract_elixir_func_def() in extract_defs.c. */
static const char *compute_elixir_func_qn(CBMExtractCtx *ctx, TSNode node) {
    if (ts_node_child_count(node) == 0) {
        return NULL;
    }
    char *macro = cbm_node_text(ctx->arena, ts_node_child(node, 0), ctx->source);
    if (!macro || (strcmp(macro, "def") != 0 && strcmp(macro, "defp") != 0 &&
                   strcmp(macro, "defmacro") != 0)) {
        return NULL;
    }
    TSNode args = ts_node_child_by_field_name(node, TS_FIELD("arguments"));
    if (ts_node_is_null(args) && ts_node_child_count(node) > 1) {
        args = ts_node_child(node, 1);
    }
    if (ts_node_is_null(args) || ts_node_child_count(args) == 0) {
        return NULL;
    }
    /* A guarded head (`def f(x) when g`) is a `when` operator around `f(x)`:
     * unwrap it exactly as the defs walk does (shared helper), or the def QN
     * the defs walk now mints has no matching call scope -- the head and every
     * call in the body would source to the Module, and the head itself would
     * land as a phantom Module -> f CALLS edge. (Upstream closes this in
     * 198e211c; this is its call-scope half, which the def-head fix needs.) */
    TSNode first_arg = cbm_elixir_def_head_unwrap_guard(ts_node_child(args, 0));
    if (ts_node_is_null(first_arg)) {
        return NULL;
    }
    const char *fk = ts_node_type(first_arg);
    char *name = NULL;
    if (strcmp(fk, "call") == 0 && ts_node_child_count(first_arg) > 0) {
        name = cbm_node_text(ctx->arena, ts_node_child(first_arg, 0), ctx->source);
    } else if (strcmp(fk, "identifier") == 0) {
        name = cbm_node_text(ctx->arena, first_arg, ctx->source);
    }
    if (!name || !name[0]) {
        return NULL;
    }
    return cbm_fqn_compute(ctx->arena, ctx->project, ctx->rel_path, name);
}

/* Resolve a Go-template named-template's QN for scope tracking. A
 * {{ define "greeting" }} ... {{ end }} is a `define_action` whose name is a
 * quoted `interpreted_string_literal` child, not a bare identifier on a `name`
 * field. The shared resolver can't strip the quotes (no source pointer), so the
 * gate lives here. Mirrors extract_gotemplate_define() so a {{ template }}/include
 * call inside the define body sources to the define's Function, not the Module. */
static const char *compute_gotemplate_func_qn(CBMExtractCtx *ctx, TSNode node) {
    if (strcmp(ts_node_type(node), "define_action") != 0) {
        return NULL;
    }
    TSNode s = cbm_find_child_by_kind(node, "interpreted_string_literal");
    if (ts_node_is_null(s)) {
        return NULL;
    }
    char *raw = cbm_node_text(ctx->arena, s, ctx->source);
    if (!raw) {
        return NULL;
    }
    size_t len = strlen(raw);
    if (len >= 2 && (raw[0] == '"' || raw[0] == '`')) {
        raw = cbm_arena_strndup(ctx->arena, raw + 1, len - 2); // strip surrounding quotes
    }
    if (!raw || !raw[0]) {
        return NULL;
    }
    return cbm_fqn_compute(ctx->arena, ctx->project, ctx->rel_path, raw);
}

/* Python: the nearest named scope around the node -- a def or a class. A def
 * or class nested in a def is qualified by that def (proj.mod.create_app.index),
 * exactly as extract_defs.cpp mints it; enclosing_class_qn alone would skip the
 * def and hand a def nested in a method its method's QN. Lambdas push no named
 * frame, so they stay transparent (upstream #1548). */
static const char *py_nearest_scope_qn(const WalkState *state) {
    for (int i = state->scope_top - SKIP_ONE; i >= 0; i--) {
        if ((state->scopes[i].kind == SCOPE_FUNC || state->scopes[i].kind == SCOPE_CLASS) &&
            state->scopes[i].qn) {
            return state->scopes[i].qn;
        }
    }
    return NULL;
}

/* C# 14 extension block members parse as local functions in the body of a
 * constructor named `extension`, which the def extractor lifts onto the
 * enclosing type as methods (#2071). Climbs the same #if/#elif/#else blocks
 * the def side's member walk (extract_csharp_extension_members) flattens, so
 * a member under a conditional still counts. The class node is the owner's
 * grandparent (its declaration_list's parent); this runs only for C# local
 * functions nested in a function, so the ts_node_parent climbs stay rare. */
static bool csharp_is_extension_member(const CBMExtractCtx *ctx, TSNode node) {
    enum { CS_EXT_COND_DEPTH_MAX = 16 };
    TSNode up = ts_node_parent(node);
    for (int hop = 0; hop < CS_EXT_COND_DEPTH_MAX && !ts_node_is_null(up); hop++) {
        const char *k = ts_node_type(up);
        if (strcmp(k, "preproc_if") != 0 && strcmp(k, "preproc_elif") != 0 &&
            strcmp(k, "preproc_else") != 0) {
            break;
        }
        up = ts_node_parent(up);
    }
    if (ts_node_is_null(up) || strcmp(ts_node_type(up), "block") != 0) {
        return false;
    }
    TSNode owner = ts_node_parent(up);
    if (ts_node_is_null(owner) || strcmp(ts_node_type(owner), "constructor_declaration") != 0) {
        return false;
    }
    TSNode body = ts_node_parent(owner);
    TSNode class_node = ts_node_is_null(body) ? body : ts_node_parent(body);
    return !ts_node_is_null(class_node) &&
           cbm_csharp_is_extension_block(owner, class_node, ctx->source);
}

// The class around `node`, else its C++ namespace: the scope the def walk names
// a function or class in.
static const char *outer_scope_qn(CBMExtractCtx *ctx, TSNode node, const WalkState *state) {
    return state->enclosing_class_qn ? state->enclosing_class_qn : cbm_cpp_namespace_qn(ctx, node);
}

// Compute function QN for scope tracking (mirrors cbm_enclosing_func_qn logic).
static const char *compute_func_qn(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec,
                                   WalkState *state) {
    /* The preprocessed view of a C/C++ file: a body whose lines are a raw
     * GoogleTest definition's is that test, whatever its expanded head reads. */
    if (ctx->pp_test_spans && strcmp(ts_node_type(node), "function_definition") == 0) {
        if (const char *raw_test = cbm_test_span_owner_qn(ctx->pp_test_spans, node)) {
            return raw_test;
        }
    }
    if (const char *overload = cbm_overload_at(ctx->result, ts_node_start_byte(node))) {
        return overload;
    }

    /* C# local functions nested in a member have no graph node. Attribute calls
     * in them to the enclosing function, whose definition span contains the
     * call site, rather than to the file node (upstream #2964). Two
     * local_function_statement shapes ARE nodes and fall through to keep the QN
     * that node carries: a top-level local function (top-level statements,
     * module-qualified) and a C# 14 extension block member (lifted onto the
     * type, class-qualified). */
    if (ctx->language == CBM_LANG_CSHARP &&
        strcmp(ts_node_type(node), "local_function_statement") == 0 && state->enclosing_func_qn &&
        state->enclosing_func_qn != ctx->module_qn && !csharp_is_extension_member(ctx, node)) {
        return state->enclosing_func_qn;
    }
    (void)spec;
    if (ctx->language == CBM_LANG_WOLFRAM) {
        return compute_wolfram_func_qn(ctx, node);
    }

    /* Go templates: {{ define "x" }} is a define_action whose name is a quoted
     * string literal — strip the quotes here (the shared resolver has no source). */
    if (ctx->language == CBM_LANG_GOTEMPLATE) {
        return compute_gotemplate_func_qn(ctx, node);
    }

    /* Lisp family (Clojure/Scheme/Racket): the def node is a list/list_lit, a
     * very general kind that also matches plain call forms. The shared resolver
     * has no source pointer to read the head symbol, so the def-vs-call gate
     * lives here (we have ctx->source). Non-def lists return NULL → no scope
     * pushed → the in-body call sources to the enclosing def, not the Module. */
    if (ctx->language == CBM_LANG_CLOJURE || ctx->language == CBM_LANG_SCHEME ||
        ctx->language == CBM_LANG_RACKET) {
        return compute_lisp_func_qn(ctx, node);
    }

    /* Elixir: def/defp/defmacro are `call` nodes (so is every in-body call).
     * Gate on the def-macro target text so only definitions push a scope. */
    if (ctx->language == CBM_LANG_ELIXIR) {
        return compute_elixir_func_qn(ctx, node);
    }

    /* Objective-C: a method_definition's selector keyword is a plain `identifier`
     * child. Resolve the call-scope QN HERE (not via the shared cbm_resolve_func_name)
     * so an in-body call sources to the method — without making the shared resolver
     * report the method as a top-level Function (the @implementation class-member
     * pass already emits the Method node; a shared-resolver name would double it). */
    if (ctx->language == CBM_LANG_OBJC && strcmp(ts_node_type(node), "method_definition") == 0) {
        TSNode id = cbm_find_child_by_kind(node, "identifier");
        if (!ts_node_is_null(id)) {
            char *mname = cbm_node_text(ctx->arena, id, ctx->source);
            if (mname && mname[0]) {
                if (state->enclosing_class_qn) {
                    return cbm_arena_sprintf(ctx->arena, "%s.%s", state->enclosing_class_qn, mname);
                }
                return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, mname,
                                                   ctx->language);
            }
        }
    }

    /* Dart: function_signature / method_signature have no `name` field; the name
     * is an `identifier` child (method_signature wraps a function_signature). The
     * shared resolver doesn't cover them, so resolve here for call-scope so an
     * in-body call sources to the function, not the Module. */
    if (ctx->language == CBM_LANG_DART && (strcmp(ts_node_type(node), "function_signature") == 0 ||
                                           strcmp(ts_node_type(node), "method_signature") == 0)) {
        TSNode sig = node;
        if (strcmp(ts_node_type(node), "method_signature") == 0) {
            TSNode fs = cbm_find_child_by_kind(node, "function_signature");
            if (!ts_node_is_null(fs)) {
                sig = fs;
            }
        }
        TSNode id = cbm_find_child_by_kind(sig, "identifier");
        if (!ts_node_is_null(id)) {
            char *nm = cbm_node_text(ctx->arena, id, ctx->source);
            if (nm && nm[0]) {
                if (state->enclosing_class_qn) {
                    return cbm_arena_sprintf(ctx->arena, "%s.%s", state->enclosing_class_qn, nm);
                }
                return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, nm,
                                                   ctx->language);
            }
        }
    }

    /* Agda: a definition is two `function` nodes — the type signature
     * (`compute : Nat -> Nat`, lhs has a `function_name` child that names the
     * def) and the body clause (`compute x = add x 1`, lhs has no function_name).
     * The shared resolver deliberately returns NULL for the body clause to avoid
     * a duplicate def, so an in-body call would source to the Module. Resolve the
     * body clause's name here (call-scope only) from the lhs head identifier so
     * the call attributes to the function. */
    if (ctx->language == CBM_LANG_AGDA && strcmp(ts_node_type(node), "function") == 0) {
        TSNode lhs = cbm_find_child_by_kind(node, "lhs");
        if (!ts_node_is_null(lhs)) {
            TSNode nm = cbm_find_child_by_kind(lhs, "function_name");
            if (ts_node_is_null(nm)) {
                /* Body clause: descend to the first leaf of the lhs (`compute x`
                 * -> the head `compute`). */
                TSNode cur = lhs;
                for (int hop = 0;
                     hop < 8 && !ts_node_is_null(cur) && ts_node_named_child_count(cur) > 0;
                     hop++) {
                    cur = ts_node_named_child(cur, 0);
                }
                nm = cur;
            }
            if (!ts_node_is_null(nm)) {
                char *name = cbm_node_text(ctx->arena, nm, ctx->source);
                if (name && name[0]) {
                    return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path,
                                                       name, ctx->language);
                }
            }
        }
    }

    /* Resolve the function name via the single shared resolver (extract_defs) so
     * call-scope attribution agrees with definition extraction across all ~130
     * grammars. The old private 4-case copy returned NULL for Fortran subroutine,
     * SCSS mixin, SQL create_function, Julia short-form, etc., so
     * push_boundary_scopes never pushed a SCOPE_FUNC and the calls inside were
     * mis-attributed to the enclosing Module (QUALITY_ANALYSIS gap #3). */
    TSNode name_node = cbm_resolve_func_name(node, ctx->language);
    TSNode qualifier = {};
    if (ts_node_is_null(name_node) &&
        (ctx->language == CBM_LANG_CPP || ctx->language == CBM_LANG_CUDA) &&
        strcmp(ts_node_type(node), "function_definition") == 0 &&
        cbm_c_misread_qualified_head(node, &qualifier, &name_node) && !ts_node_is_null(name_node)) {
        return cbm_arena_sprintf(ctx->arena, "%s.%s",
                                 cbm_scoped_fqn(ctx, outer_scope_qn(ctx, node, state),
                                                cbm_node_text(ctx->arena, qualifier, ctx->source)),
                                 cbm_node_text(ctx->arena, name_node, ctx->source));
    }
    if (ts_node_is_null(name_node)) {
        return NULL;
    }

    char *name = cbm_func_name_node_text(ctx->arena, name_node, ctx->source, ctx->language);
    if (!name || !name[0]) {
        return NULL;
    }

    /* GoogleTest `TEST(Suite, Case) {...}` and its four siblings: the def
     * extractor names the definition TEST_Suite_Case (#1266). Name the call
     * scope through the same helper, or every call in the body names a
     * definition that was never minted and is sourced at the File node. */
    if (char *test_name = cbm_cpp_test_macro_name(
            ctx->arena, cbm_cpp_test_macro_names_on(ctx->language), name, node, ctx->source)) {
        name = test_name;
    }

    /* C++/CUDA out-of-line method `void Foo::bar() {...}`: the def extractor
     * records this as Method "proj.file.Foo.bar". The call-scope QN must match
     * (be class-qualified) so an in-body call sources to the method, not a bare
     * "proj.file.bar" that no node carries (#554/#621). The out-of-line def is
     * at namespace scope, so the class comes from the qualified declarator. */
    if ((ctx->language == CBM_LANG_CPP || ctx->language == CBM_LANG_CUDA) &&
        strcmp(ts_node_type(node), "function_definition") == 0) {
        bool names_class = false;
        const char *scope_name = cbm_cpp_out_of_line_scope(ctx, node, &names_class);
        if (scope_name) {
            return cbm_arena_sprintf(
                ctx->arena, "%s.%s",
                cbm_scoped_fqn(ctx, outer_scope_qn(ctx, node, state), scope_name), name);
        }
    }

    /* Go method `func (s *Storage) Close() {...}`: the def extractor records
     * this as Method "proj.pkg.Storage.Close" (receiver-qualified, upstream
     * #1909). The call-scope QN must match, or every call inside the method
     * body falls back to File-node attribution. Same ONE formula as the def
     * side: cbm_go_receiver_type_name + cbm_fqn_compute_source_lang. A NULL
     * type QN (allocation failure) keeps the flat QN, as the def side does. */
    if (ctx->language == CBM_LANG_GO && strcmp(ts_node_type(node), "method_declaration") == 0) {
        TSNode recv = ts_node_child_by_field_name(node, TS_FIELD("receiver"));
        if (!ts_node_is_null(recv)) {
            char *recv_type = cbm_go_receiver_type_name(ctx->arena, recv, ctx->source);
            if (recv_type && recv_type[0]) {
                const char *type_qn = cbm_fqn_compute_source_lang(
                    ctx->arena, ctx->project, ctx->rel_path, recv_type, ctx->language);
                if (type_qn) {
                    return cbm_arena_sprintf(ctx->arena, "%s.%s", type_qn, name);
                }
            }
        }
    }

    /* Go init(): the def extractor folds the file basename and the init's
     * per-file ordinal into the QN so every init in a package survives the
     * upsert (upstream #1910). Name it through the same cbm_go_init_qn, or
     * init-body calls fall back to File-node attribution. A NULL base QN
     * (allocation failure) keeps the flat QN, as the receiver branch does. */
    if (ctx->language == CBM_LANG_GO && strcmp(name, "init") == 0 &&
        strcmp(ts_node_type(node), "function_declaration") == 0) {
        const char *base_qn = cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path,
                                                          name, ctx->language);
        if (base_qn) {
            return cbm_go_init_qn(ctx->arena, base_qn, ctx->rel_path, node, ctx->source);
        }
    }

    /* Nix: a binding's own attrpath contributes scope (`a.b.fn = …`), and the def
     * extractor bakes it into the def QN. Compose it identically here — otherwise
     * an in-body call sources to a QN one or more segments short of the def, and
     * the edge is dropped at write. */
    const char *qn_name = name;
    if (ctx->language == CBM_LANG_NIX) {
        qn_name = cbm_nix_qn_name(ctx->arena, node, ctx->source, name);
        if (!qn_name || !qn_name[0]) {
            return NULL;
        }
    }

    const char *outer_qn = ctx->language == CBM_LANG_PYTHON ? py_nearest_scope_qn(state)
                                                            : outer_scope_qn(ctx, node, state);
    if (outer_qn) {
        return cbm_arena_sprintf(ctx->arena, "%s.%s", outer_qn, qn_name);
    }
    /* Java/Go: directory-based module so this enclosing-func QN matches the def
     * QN and the LSP caller_qn (the lsp_resolve join keys on exact equality). */
    return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, qn_name,
                                       ctx->language);
}

// Compute class QN for scope tracking.
static const char *compute_class_qn(CBMExtractCtx *ctx, TSNode node, const WalkState *state) {
    /* Nix: an attrset-valued `binding` is a named scope. Same shared helper the def
     * extractor's compute_class_qn uses — these are two separate functions, and a
     * one-segment disagreement between them drops every CALLS edge sourced from a
     * nested binding. */
    if (ctx->language == CBM_LANG_NIX) {
        return cbm_nix_binding_scope_qn(ctx, node, state ? state->enclosing_class_qn : NULL);
    }
    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    /* Newer tree-sitter-kotlin: class/object name is a type_identifier child. */
    if (ts_node_is_null(name_node) && ctx->language == CBM_LANG_KOTLIN) {
        name_node = cbm_find_child_by_kind(node, "type_identifier");
    }
    /* Objective-C: class_interface / class_implementation have no `name` field;
     * the class name is a plain `identifier` child. Without this the walk pushes
     * no class scope, so a method body's calls source to the Module and the
     * method itself is mis-extracted as a top-level Function (not a Method). */
    if (ts_node_is_null(name_node) && ctx->language == CBM_LANG_OBJC) {
        name_node = cbm_find_child_by_kind(node, "identifier");
    }
    /* Rust: impl_item has no `name` field; the implementing type is in the `type`
     * field (`impl Calc {...}` / `impl Trait for Calc {...}` both -> Calc). The
     * dedicated impl handler in push_boundary_scopes is dead code (impl_item is in
     * rust_class_types, so the class branch runs first and lands here), so resolve
     * the type here. Without a class scope, an impl method's QN drops the type
     * (proj.file.method) and no longer matches the class-qualified def-side Method
     * node, so in-body calls fall back to the Module. */
    if (ts_node_is_null(name_node) && ctx->language == CBM_LANG_RUST &&
        strcmp(ts_node_type(node), "impl_item") == 0) {
        name_node = ts_node_child_by_field_name(node, TS_FIELD("type"));
    }
    if (ts_node_is_null(name_node)) {
        return NULL;
    }

    char *name = cbm_node_text(ctx->arena, name_node, ctx->source);
    if (!name || !name[0]) {
        return NULL;
    }
    /* Rust: the impl's type text carries its generic arguments (`impl<T> Gen<T>`,
     * `impl<'a> Parser<'a>`), which the def side strips before naming the type
     * (extract_defs.cpp extract_rust_impl: `Buffer<T>` -> `Buffer`). Strip them the
     * same way, or every method of a generic impl gets a scope QN no node carries
     * and all its calls fall back to the File node (upstream 09c4885e, fed5cbf9). */
    if (ctx->language == CBM_LANG_RUST && strcmp(ts_node_type(node), "impl_item") == 0) {
        char *lt = strchr(name, '<');
        if (lt == name) {
            return NULL; /* `<T as Tr>`-style self type: no name to scope by */
        }
        if (lt) {
            *lt = '\0';
        }
    }

    /* Nested class: prefix with the enclosing class QN (Outer.Inner) so this
     * scope QN matches the def-side class QN (extract_defs.c compute_class_qn /
     * extract_class_def), which the lsp_resolve join requires for nested types.
     * Python: a class inside a def is qualified by the def (py_nearest_scope_qn). */
    const char *outer_qn = NULL;
    if (state) {
        outer_qn = ctx->language == CBM_LANG_PYTHON ? py_nearest_scope_qn(state)
                                                    : outer_scope_qn(ctx, node, state);
    }
    if (outer_qn) {
        return cbm_arena_sprintf(ctx->arena, "%s.%s", outer_qn, name);
    }

    /* Java/Go: directory-based module (see compute_func_qn). */
    return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, name,
                                       ctx->language);
}

/* Forward declaration */
static bool is_string_node(const char *kind);

// --- Module-level constant collection ---

static void handle_string_constants(CBMExtractCtx *ctx, TSNode node, const WalkState *state) {
    /* Only collect at module level (not inside functions/classes) */
    if (state->enclosing_func_qn != NULL && state->enclosing_func_qn != ctx->module_qn) {
        return;
    }

    const char *kind = ts_node_type(node);

    /* Python: expression_statement → assignment → identifier = string */
    /* Go: short_var_declaration, const_spec */
    /* JS/TS: variable_declarator, lexical_declaration */
    if (strcmp(kind, "assignment") != 0 && strcmp(kind, "expression_statement") != 0 &&
        strcmp(kind, "short_var_declaration") != 0 && strcmp(kind, "const_spec") != 0 &&
        strcmp(kind, "variable_declarator") != 0) {
        return;
    }

    /* Find name (left side) and value (right side) */
    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("left"));
    TSNode value_node = ts_node_child_by_field_name(node, TS_FIELD("right"));

    /* Some grammars use "name" + "value" fields */
    if (ts_node_is_null(name_node)) {
        name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    }
    if (ts_node_is_null(value_node)) {
        value_node = ts_node_child_by_field_name(node, TS_FIELD("value"));
    }

    if (ts_node_is_null(name_node) || ts_node_is_null(value_node)) {
        return;
    }

    /* Name must be an identifier */
    const char *name_kind = ts_node_type(name_node);
    if (strcmp(name_kind, "identifier") != 0 && strcmp(name_kind, "constant") != 0) {
        return;
    }

    /* Value must be a string literal (template literals flatten to "{}" form) */
    const char *value_kind = ts_node_type(value_node);
    const char *flat_value = NULL;
    if (strcmp(value_kind, "template_string") == 0) {
        flat_value = cbm_template_string_text(ctx->arena, value_node, ctx->source);
        if (!flat_value) {
            return;
        }
    } else if (!is_string_node(value_kind)) {
        return;
    }

    char *name = cbm_node_text(ctx->arena, name_node, ctx->source);
    char *value =
        flat_value ? (char *)flat_value : cbm_node_text(ctx->arena, value_node, ctx->source);
    if (!name || !name[0] || !value || !value[0]) {
        return;
    }

    /* Strip quotes from value (template values are already unquoted) */
    int vlen = (int)strlen(value);
    if (!flat_value && vlen >= CBM_QUOTE_PAIR && (value[0] == '"' || value[0] == '\'')) {
        value = cbm_arena_strndup(ctx->arena, value + SKIP_ONE, (size_t)(vlen - PAIR_LEN));
        if (!value) {
            return;
        }
    }

    /* Add to constant map */
    CBMStringConstantMap *map = &ctx->string_constants;
    if (map->count < CBM_MAX_STRING_CONSTANTS) {
        map->names[map->count] = name;
        map->values[map->count] = value;
        map->count++;
    }
}

// --- String literal collection ---

static bool is_string_node(const char *kind) {
    /* Common string literal node types across tree-sitter grammars */
    return (strcmp(kind, "string_literal") == 0 || strcmp(kind, "string") == 0 ||
            strcmp(kind, "string_content") == 0 ||
            strcmp(kind, "interpreted_string_literal") == 0 ||
            strcmp(kind, "raw_string_literal") == 0 || strcmp(kind, "string_value") == 0 ||
            /* YAML string types */
            strcmp(kind, "double_quote_scalar") == 0 || strcmp(kind, "single_quote_scalar") == 0);
}

static void handle_string_refs(CBMExtractCtx *ctx, TSNode node, const WalkState *state) {
    const char *kind = ts_node_type(node);
    /* JS/TS template literals: flatten ${...} substitutions to "{}" so URL-ish
     * template strings become string_refs with the canonical placeholder shape
     * shared with server route paths (issue #1006). */
    if (strcmp(kind, "template_string") == 0) {
        const char *flat = cbm_template_string_text(ctx->arena, node, ctx->source);
        if (!flat) {
            return;
        }
        int kind_val = cbm_classify_string(flat, (int)strlen(flat));
        if (kind_val < 0) {
            return;
        }
        CBMStringRef ref = {
            .value = flat,
            .enclosing_func_qn =
                state->enclosing_func_qn ? state->enclosing_func_qn : ctx->module_qn,
            .kind = (CBMStringRefKind)kind_val,
        };
        cbm_stringref_push(&ctx->result->string_refs, ctx->arena, ref);
        return;
    }
    if (!is_string_node(kind)) {
        return;
    }

    /* Extract string content */
    char *text = cbm_node_text(ctx->arena, node, ctx->source);
    if (!text || !text[0]) {
        return;
    }

    /* Strip quotes if present */
    int len = (int)strlen(text);
    const char *content = text;
    if (len >= CBM_QUOTE_PAIR && (text[0] == '"' || text[0] == '\'')) {
        content = text + SKIP_ONE;
        len -= PAIR_LEN;
        if (len <= 0) {
            return;
        }
    }

    /* Classify */
    int kind_val = cbm_classify_string(content, len);
    if (kind_val < 0) {
        return;
    }

    /* Build null-terminated content string in arena */
    char *val = cbm_arena_strndup(ctx->arena, content, (size_t)len);
    if (!val) {
        return;
    }

    CBMStringRef ref = {
        .value = val,
        .enclosing_func_qn = state->enclosing_func_qn ? state->enclosing_func_qn : ctx->module_qn,
        .kind = (CBMStringRefKind)kind_val,
    };
    cbm_stringref_push(&ctx->result->string_refs, ctx->arena, ref);
}

// --- URL-builder helpers (issue #1009) ---

/* Map-aware template flatten for builder bodies: a ${...} substitution that is
 * a bare identifier or a call to an already-recorded name (const or an earlier
 * builder in the same file) inlines that value; anything else becomes "{}".
 * The query string is not part of a route's identity, so the result is
 * truncated at the first '?'. Handles the composed-builder shape
 * `return `${basePath(id)}?${params}``. */
static const char *builder_template_text(CBMExtractCtx *ctx, TSNode node) {
    enum { BLD_BUF = 512 };
    char buf[BLD_BUF];
    size_t pos = 0;
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_named_child(node, i);
        const char *k = ts_node_type(c);
        const char *piece = NULL;
        if (strcmp(k, "string_fragment") == 0) {
            piece = cbm_node_text(ctx->arena, c, ctx->source);
        } else if (strcmp(k, "template_substitution") == 0) {
            piece = "{}";
            if (ts_node_named_child_count(c) > 0) {
                TSNode expr = ts_node_named_child(c, 0);
                /* `${basePath(id)}` inlines a builder, `${BASE}` a const. A bare
                 * name never resolves to a builder: that reads the function. */
                bool want_builder = strcmp(ts_node_type(expr), "call_expression") == 0;
                TSNode name_node =
                    want_builder ? ts_node_child_by_field_name(expr, TS_FIELD("function")) : expr;
                if (!ts_node_is_null(name_node) &&
                    strcmp(ts_node_type(name_node), "identifier") == 0) {
                    char *nm = cbm_node_text(ctx->arena, name_node, ctx->source);
                    if (nm) {
                        const CBMStringConstantMap *map = &ctx->string_constants;
                        for (int mi = 0; mi < map->count; mi++) {
                            if (map->values[mi] && map->is_url_builder[mi] == want_builder &&
                                strcmp(map->names[mi], nm) == 0) {
                                piece = map->values[mi];
                                break;
                            }
                        }
                    }
                }
            }
        } else {
            continue;
        }
        if (!piece) {
            continue;
        }
        size_t pl = strlen(piece);
        if (pos + pl >= BLD_BUF) {
            return NULL;
        }
        memcpy(buf + pos, piece, pl);
        pos += pl;
    }
    /* Route identity excludes the query string. */
    for (size_t qi = 0; qi < pos; qi++) {
        if (buf[qi] == '?') {
            pos = qi;
            break;
        }
    }
    if (pos == 0) {
        return NULL;
    }
    return cbm_arena_strndup(ctx->arena, buf, pos);
}

/* Flatten a string-ish node (plain string or template literal) to text. */
static const char *url_builder_literal_text(CBMExtractCtx *ctx, TSNode value_node) {
    const char *kind = ts_node_type(value_node);
    if (strcmp(kind, "template_string") == 0) {
        return builder_template_text(ctx, value_node);
    }
    if (!is_string_node(kind)) {
        return NULL;
    }
    char *text = cbm_node_text(ctx->arena, value_node, ctx->source);
    if (!text || !text[0]) {
        return NULL;
    }
    int len = (int)strlen(text);
    if (len >= CBM_QUOTE_PAIR && (text[0] == '"' || text[0] == '\'')) {
        text = cbm_arena_strndup(ctx->arena, text + SKIP_ONE, (size_t)(len - PAIR_LEN));
    }
    /* Route identity excludes the query string, exactly as the template path
     * does. Keeping it here would mint `/api/users?active=1` as a Route, which
     * cbm_route_canon_path does not strip either, so the call site could never
     * join the server's `/api/users`. */
    const char *q = strchr(text, '?');
    if (q) {
        if (q == text) {
            return NULL;
        }
        text = cbm_arena_strndup(ctx->arena, text, (size_t)(q - text));
    }
    return text;
}

/* A route-shaped URL literal: an absolute path that classifies as a URL. */
static const char *builder_route_url(CBMExtractCtx *ctx, TSNode value_node) {
    const char *url = url_builder_literal_text(ctx, value_node);
    if (!url || url[0] != '/' || cbm_classify_string(url, (int)strlen(url)) != CBM_STRREF_URL) {
        return NULL;
    }
    return url;
}

static void record_url_builder(CBMExtractCtx *ctx, const char *name, const char *url) {
    if (!name || !name[0] || !url) {
        return;
    }
    CBMStringConstantMap *map = &ctx->string_constants;
    for (int i = 0; i < map->count; i++) {
        if (strcmp(map->names[i], name) == 0) {
            if (map->is_url_builder[i] && map->values[i] && strcmp(map->values[i], url) != 0) {
                map->values[i] = NULL; /* ambiguous builder */
            }
            return;
        }
    }
    if (map->count < CBM_MAX_STRING_CONSTANTS) {
        map->names[map->count] = name;
        map->values[map->count] = url;
        map->is_url_builder[map->count] = true;
        map->count++;
    }
}

/* Every `return` this function owns yields a route-shaped URL literal. A body
 * that also returns a computed path (`return computePath(kind)`) would attribute
 * its one literal to call sites that never produce it, so a mixed builder is
 * declined rather than guessed. Returns inside a nested function belong to that
 * function, not to this one. */
static bool builder_returns_only_urls(CBMExtractCtx *ctx, TSNode func) {
    TSNode body = ts_node_child_by_field_name(func, TS_FIELD("body"));
    if (ts_node_is_null(body)) {
        return false;
    }
    bool only_urls = true;
    TSTreeCursor cursor = ts_tree_cursor_new(body);
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(node), "return_statement") == 0 &&
            ts_node_eq(cbm_find_enclosing_func(node, ctx->language), func)) {
            if (ts_node_named_child_count(node) == 0 ||
                !builder_route_url(ctx, ts_node_named_child(node, 0))) {
                only_urls = false;
                break;
            }
        }
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            continue;
        }
        if (ts_tree_cursor_goto_next_sibling(&cursor)) {
            continue;
        }
        bool found = false;
        while (ts_tree_cursor_goto_parent(&cursor)) {
            if (ts_tree_cursor_goto_next_sibling(&cursor)) {
                found = true;
                break;
            }
        }
        if (!found) {
            break;
        }
    }
    ts_tree_cursor_delete(&cursor);
    return only_urls;
}

/* URL-builder helper pattern (issue #1009): a small function whose return value
 * is a URL-shaped literal, consumed as `client(buildPath(id))`. The literal
 * never appears as a call argument, so first_string_arg resolution cannot see
 * it; record `functionName -> url` in the per-file constant map and let the
 * call-site call_expression branch resolve it. Covers `return`-statement bodies
 * and arrow-function expression bodies.
 *
 * JS/TS only. The predicate accepts any absolute pathname, and `return` plus a
 * string literal is also the shape of every C or Go helper handing back a
 * filesystem path (`/etc/...`, `/proc/self/...`); recording those would mint a
 * Route node and an HTTP_CALLS edge in a language that speaks no HTTP. */
static void handle_url_builders(CBMExtractCtx *ctx, TSNode node, const WalkState *state) {
    if (ctx->language != CBM_LANG_JAVASCRIPT && ctx->language != CBM_LANG_TYPESCRIPT &&
        ctx->language != CBM_LANG_TSX) {
        return;
    }
    const char *kind = ts_node_type(node);

    if (strcmp(kind, "arrow_function") == 0) {
        TSNode body = ts_node_child_by_field_name(node, TS_FIELD("body"));
        if (ts_node_is_null(body) || strcmp(ts_node_type(body), "statement_block") == 0) {
            return;
        }
        const char *url = builder_route_url(ctx, body);
        if (!url) {
            return;
        }
        TSNode parent = ts_node_parent(node);
        if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "variable_declarator") == 0) {
            TSNode name_node = ts_node_child_by_field_name(parent, TS_FIELD("name"));
            if (!ts_node_is_null(name_node)) {
                record_url_builder(ctx, cbm_node_text(ctx->arena, name_node, ctx->source), url);
            }
        }
        return;
    }

    if (strcmp(kind, "return_statement") != 0) {
        return;
    }
    if (!state->enclosing_func_qn || state->enclosing_func_qn == ctx->module_qn) {
        return;
    }
    if (ts_node_named_child_count(node) == 0) {
        return;
    }
    const char *url = builder_route_url(ctx, ts_node_named_child(node, 0));
    if (!url) {
        return;
    }
    TSNode func = cbm_find_enclosing_func(node, ctx->language);
    if (ts_node_is_null(func) || !builder_returns_only_urls(ctx, func)) {
        return;
    }
    const char *name = strrchr(state->enclosing_func_qn, '.');
    name = name ? name + 1 : state->enclosing_func_qn;
    record_url_builder(ctx, name, url);
}

// --- YAML nested field extraction (D2) ---

/* Recursively walk YAML block_mapping_pair nodes, building dotted key paths.
 * Emits string_refs with key_path for leaf values that are URLs or config values.
 * Example: body.operational_info.post_url → "https://..." */
// Classify and emit a YAML leaf value as a string_ref with key_path.
static void emit_yaml_leaf_value(CBMExtractCtx *ctx, TSNode val, const char *path) {
    char *val_text = cbm_node_text(ctx->arena, val, ctx->source);
    if (!val_text || !val_text[0]) {
        return;
    }

    int vlen = (int)strlen(val_text);
    const char *content = val_text;
    if (vlen >= CBM_QUOTE_PAIR && (val_text[0] == '"' || val_text[0] == '\'')) {
        content = val_text + SKIP_ONE;
        vlen -= PAIR_LEN;
        if (vlen <= 0) {
            return;
        }
    }

    int kind_val = cbm_classify_string(content, vlen);
    if (kind_val < 0) {
        return;
    }

    char *stored = cbm_arena_strndup(ctx->arena, content, (size_t)vlen);
    if (!stored) {
        return;
    }

    CBMStringRef ref = {
        .value = stored,
        .enclosing_func_qn = ctx->module_qn,
        .key_path = path,
        .kind = (CBMStringRefKind)kind_val,
    };
    cbm_stringref_push(&ctx->result->string_refs, ctx->arena, ref);
}

typedef struct {
    TSNode node;
    const char *prefix;
} yaml_walk_frame_t;
/* On-stack first chunk of the key-path walk; wider mappings spill to the heap
 * through cbm_walk_stack_reserve instead of dropping frames (#2388). */
#define YAML_WALK_STACK_INLINE CBM_SZ_256

/* Push block_mapping children of a block_node/block_mapping value onto the walk
 * stack, growing it as needed. False when the stack could not grow (logged by
 * cbm_walk_stack_reserve as extract.walk_stack_alloc_failed). */
static bool push_yaml_block_children(TSNode val, const char *path, yaml_walk_frame_t **stack,
                                     int *cap, int *top, const yaml_walk_frame_t *inline_buf) {
    uint32_t vnc = ts_node_named_child_count(val);
    if (!cbm_walk_stack_reserve((void **)stack, cap, *top + (int)vnc, sizeof(yaml_walk_frame_t),
                                inline_buf, "yaml_key_paths")) {
        return false;
    }
    for (int vi = (int)vnc - SKIP_ONE; vi >= 0; vi--) {
        TSNode vc = ts_node_named_child(val, (uint32_t)vi);
        const char *vctype = ts_node_type(vc);
        if (strcmp(vctype, "block_mapping") == 0 || strcmp(vctype, "block_mapping_pair") == 0) {
            (*stack)[(*top)++] = (yaml_walk_frame_t){vc, path};
        }
    }
    return true;
}

static void walk_yaml_mapping(CBMExtractCtx *ctx, TSNode root, const char *root_prefix) {
    yaml_walk_frame_t inline_stack[YAML_WALK_STACK_INLINE];
    yaml_walk_frame_t *stack = inline_stack;
    int cap = YAML_WALK_STACK_INLINE;
    int top = 0;
    stack[top++] = (yaml_walk_frame_t){root, root_prefix};
    bool grown = true;

    while (grown && top > 0) {
        yaml_walk_frame_t frame = stack[--top];
        TSNode node = frame.node;
        const char *prefix = frame.prefix;
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode child = ts_node_named_child(node, i);
            if (strcmp(ts_node_type(child), "block_mapping_pair") != 0) {
                continue;
            }
            TSNode key = ts_node_child_by_field_name(child, TS_FIELD("key"));
            if (ts_node_is_null(key)) {
                continue;
            }
            char *key_text = cbm_node_text(ctx->arena, key, ctx->source);
            if (!key_text || !key_text[0]) {
                continue;
            }
            const char *path =
                prefix ? cbm_arena_sprintf(ctx->arena, "%s.%s", prefix, key_text) : key_text;
            TSNode val = ts_node_child_by_field_name(child, TS_FIELD("value"));
            if (ts_node_is_null(val)) {
                continue;
            }
            const char *vk = ts_node_type(val);
            if (strcmp(vk, "block_node") == 0 || strcmp(vk, "block_mapping") == 0) {
                grown = push_yaml_block_children(val, path, &stack, &cap, &top, inline_stack);
                if (!grown) {
                    break;
                }
                continue;
            }
            emit_yaml_leaf_value(ctx, val, path);
        }
    }
    cbm_walk_stack_release(stack, inline_stack);
}

/* ── Infrastructure binding extraction ─────────────────────────────
 * Scan YAML/JSON/HCL list items for topic→URL pairs.
 * Patterns detected:
 *   YAML: {topic: X, config: {push_endpoint: URL}} (Pub/Sub subscription)
 *   YAML: {uri: URL, body: ...} (Cloud Scheduler)
 *   YAML: {queue: X, uri: URL} (Cloud Tasks)
 *   HCL: resource "google_pubsub_subscription" { topic=X, push_config{push_endpoint=URL} }
 *
 * Works by collecting key-value pairs in each mapping, then checking for
 * known source+target patterns. Language-agnostic: the key names are the signal. */

/* Source key names (topic/queue/schedule identifier) */
static int is_source_key(const char *key) {
    return (strcmp(key, "topic") == 0 || strcmp(key, "queue") == 0 ||
            strcmp(key, "queue_name") == 0 || strcmp(key, "subscription") == 0 ||
            strcmp(key, "subject") == 0 || strcmp(key, "channel") == 0 ||
            strcmp(key, "stream") == 0);
}

/* Target key names (endpoint URL) */
static int is_target_key(const char *key) {
    return (strcmp(key, "push_endpoint") == 0 || strcmp(key, "uri") == 0 ||
            strcmp(key, "url") == 0 || strcmp(key, "endpoint") == 0 ||
            strcmp(key, "http_target") == 0 || strcmp(key, "target_url") == 0 ||
            strcmp(key, "webhook_url") == 0 || strcmp(key, "callback_url") == 0);
}

/* Infer broker type from surrounding context */
static const char *infer_broker(const char *file_path, const char *source_key) {
    if (strstr(file_path, "pubsub") || strstr(file_path, "pub-sub") ||
        strstr(file_path, "pub_sub")) {
        return "pubsub";
    }
    if (strstr(file_path, "scheduler") || strstr(file_path, "schedule") ||
        strstr(file_path, "cron")) {
        return "cloud_scheduler";
    }
    if (strstr(file_path, "task") || strcmp(source_key, "queue") == 0 ||
        strcmp(source_key, "queue_name") == 0) {
        return "cloud_tasks";
    }
    if (strstr(file_path, "kafka") || strcmp(source_key, "stream") == 0) {
        return "kafka";
    }
    if (strstr(file_path, "sqs") || strstr(file_path, "sns")) {
        return "sqs";
    }
    return "async";
}

/* Scan a YAML mapping for source+target key pairs.
 * Collects all key-value pairs at this level and one level deep (for nested config:). */
// Strip quotes from a YAML scalar value.
static char *strip_yaml_quotes(CBMArena *a, char *v) {
    if (!v || !v[0]) {
        return v;
    }
    int vlen = (int)strlen(v);
    if (vlen >= CBM_QUOTE_PAIR && (v[0] == '"' || v[0] == '\'')) {
        return cbm_arena_strndup(a, v + SKIP_ONE, (size_t)(vlen - PAIR_LEN));
    }
    return v;
}

// Scan a nested YAML block_mapping for target keys (push_endpoint, uri, etc.).
static void scan_nested_mapping_targets(CBMExtractCtx *ctx, TSNode val, const char **targets,
                                        int *n_targets) {
    uint32_t vnc = ts_node_named_child_count(val);
    for (uint32_t vi = 0; vi < vnc; vi++) {
        TSNode vc = ts_node_named_child(val, vi);
        if (strcmp(ts_node_type(vc), "block_mapping") != 0) {
            continue;
        }
        uint32_t mnc = ts_node_named_child_count(vc);
        for (uint32_t mi = 0; mi < mnc; mi++) {
            TSNode mp = ts_node_named_child(vc, mi);
            if (strcmp(ts_node_type(mp), "block_mapping_pair") != 0) {
                continue;
            }
            TSNode mk = ts_node_child_by_field_name(mp, TS_FIELD("key"));
            TSNode mv = ts_node_child_by_field_name(mp, TS_FIELD("value"));
            if (ts_node_is_null(mk) || ts_node_is_null(mv)) {
                continue;
            }
            char *mktext = cbm_node_text(ctx->arena, mk, ctx->source);
            if (mktext && is_target_key(mktext) && *n_targets < MAX_INFRA_BINDINGS) {
                char *mvtext =
                    strip_yaml_quotes(ctx->arena, cbm_node_text(ctx->arena, mv, ctx->source));
                if (mvtext && strstr(mvtext, "://")) {
                    targets[(*n_targets)++] = mvtext;
                }
            }
        }
    }
}

// Emit infra bindings for each source × target pair combination.
static void emit_infra_bindings(CBMExtractCtx *ctx, const char **sources, const char **source_keys,
                                int n_sources, const char **targets, int n_targets) {
    for (int si = 0; si < n_sources; si++) {
        for (int ti = 0; ti < n_targets; ti++) {
            if (!sources[si] || !targets[ti]) {
                continue;
            }
            CBMInfraBinding ib = {
                .source_name = sources[si],
                .target_url = targets[ti],
                .broker = infer_broker(ctx->rel_path, source_keys[si]),
            };
            cbm_infrabinding_push(&ctx->result->infra_bindings, ctx->arena, ib);
        }
    }
}

static void scan_mapping_for_bindings(CBMExtractCtx *ctx, TSNode mapping) {
    const char *sources[MAX_INFRA_BINDINGS] = {NULL};
    const char *source_keys[MAX_INFRA_BINDINGS] = {NULL};
    int n_sources = 0;
    const char *targets[MAX_INFRA_BINDINGS] = {NULL};
    int n_targets = 0;

    uint32_t nc = ts_node_named_child_count(mapping);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode pair = ts_node_named_child(mapping, i);
        if (strcmp(ts_node_type(pair), "block_mapping_pair") != 0) {
            continue;
        }
        TSNode key = ts_node_child_by_field_name(pair, TS_FIELD("key"));
        TSNode val = ts_node_child_by_field_name(pair, TS_FIELD("value"));
        if (ts_node_is_null(key) || ts_node_is_null(val)) {
            continue;
        }
        char *k = cbm_node_text(ctx->arena, key, ctx->source);
        if (!k) {
            continue;
        }

        const char *vtype = ts_node_type(val);
        if (strcmp(vtype, "block_node") != 0 && strcmp(vtype, "block_mapping") != 0) {
            char *v = strip_yaml_quotes(ctx->arena, cbm_node_text(ctx->arena, val, ctx->source));
            if (is_source_key(k) && n_sources < MAX_INFRA_BINDINGS) {
                sources[n_sources] = v;
                source_keys[n_sources] = k;
                n_sources++;
            }
            if (is_target_key(k) && n_targets < MAX_INFRA_BINDINGS && v && strstr(v, "://")) {
                targets[n_targets++] = v;
            }
        } else {
            scan_nested_mapping_targets(ctx, val, targets, &n_targets);
        }
    }

    emit_infra_bindings(ctx, sources, source_keys, n_sources, targets, n_targets);
}

/* On-stack first chunk of the binding scan; wider subtrees spill to the heap
 * through cbm_walk_stack_reserve instead of dropping nodes (#2388). */
#define INFRA_SCAN_STACK_INLINE CBM_SZ_512
static void scan_yaml_for_infra_bindings(CBMExtractCtx *ctx, TSNode root) {
    TSNode inline_stack[INFRA_SCAN_STACK_INLINE];
    TSNode *stack = inline_stack;
    int cap = INFRA_SCAN_STACK_INLINE;
    int top = 0;
    stack[top++] = root;
    while (top > 0) {
        TSNode node = stack[--top];
        if (strcmp(ts_node_type(node), "block_mapping") == 0) {
            scan_mapping_for_bindings(ctx, node);
        }
        uint32_t nc = ts_node_named_child_count(node);
        if (!cbm_walk_stack_reserve((void **)&stack, &cap, top + (int)nc, sizeof(TSNode),
                                    inline_stack, "yaml_infra_bindings")) {
            break;
        }
        for (int i = (int)nc - SKIP_ONE; i >= 0; i--) {
            stack[top++] = ts_node_named_child(node, (uint32_t)i);
        }
    }
    cbm_walk_stack_release(stack, inline_stack);
}

/* ── HCL infrastructure binding extraction ───────────────────────────
 * Scan HCL block nodes (resource, dynamic) for attribute pairs
 * where one is a source key (topic, queue_name) and another is a
 * target key (uri, push_endpoint). Handles nested blocks like
 * push_config { push_endpoint = "..." }. */
// Extract a string value from an HCL attribute value node.  The tree-sitter-hcl
// grammar wraps the literal: attribute → (identifier)(expression → literal_value
// → string_lit → template_literal).  Descend through the expression/literal_value
// wrappers to reach the actual string token before reading it.
static char *extract_hcl_string_val(CBMArena *a, TSNode val_node, const char *source) {
    enum { HCL_MAX_UNWRAP = 5 };
    for (int depth = 0; depth < HCL_MAX_UNWRAP; depth++) {
        const char *vk = ts_node_type(val_node);
        if (strcmp(vk, "expression") == 0 || strcmp(vk, "literal_value") == 0) {
            if (ts_node_named_child_count(val_node) == 0) {
                return NULL;
            }
            val_node = ts_node_named_child(val_node, 0);
            continue;
        }
        if (strcmp(vk, "quoted_template") == 0 || strcmp(vk, "template_literal") == 0 ||
            strcmp(vk, "string_lit") == 0) {
            char *val = cbm_node_text(a, val_node, source);
            return strip_yaml_quotes(a, val);
        }
        return NULL;
    }
    return NULL;
}

// The tree-sitter-hcl grammar nests a block's attributes/sub-blocks inside a
// `body` child rather than directly under the block. Return that body node so
// scanners iterate the right level; fall back to the block itself if no body.
static TSNode hcl_block_body(TSNode block) {
    TSNode body = cbm_find_child_by_kind(block, "body");
    return ts_node_is_null(body) ? block : body;
}

// Scan a nested HCL block for target keys (push_endpoint, uri, etc.).
static void scan_hcl_nested_block_targets(CBMExtractCtx *ctx, TSNode block, const char **targets,
                                          int *n_targets) {
    TSNode body = hcl_block_body(block);
    uint32_t bnc = ts_node_named_child_count(body);
    for (uint32_t bi = 0; bi < bnc; bi++) {
        TSNode bchild = ts_node_named_child(body, bi);
        if (strcmp(ts_node_type(bchild), "attribute") != 0) {
            continue;
        }
        TSNode bkey = ts_node_named_child(bchild, 0);
        TSNode bval = ts_node_named_child(bchild, SKIP_ONE);
        if (ts_node_is_null(bkey) || ts_node_is_null(bval)) {
            continue;
        }
        char *bk = cbm_node_text(ctx->arena, bkey, ctx->source);
        if (!bk || !is_target_key(bk)) {
            continue;
        }
        char *bv = extract_hcl_string_val(ctx->arena, bval, ctx->source);
        if (bv && strstr(bv, "://") && *n_targets < MAX_INFRA_BINDINGS) {
            targets[(*n_targets)++] = bv;
        }
    }
}

/* A scheduler/cron job has no topic/queue source key — its identity is the
 * resource itself, and the binding target is the job's invocation endpoint
 * (uri / http_target / pubsub_target).  Detect such a block by its first label
 * (resource type, e.g. "google_cloud_scheduler_job") and return the job's
 * synthetic source name (its second label / resource name), or NULL if the
 * block is not a scheduler job.  Sets *broker_out to the scheduler broker id. */
static const char *hcl_scheduler_source(CBMExtractCtx *ctx, TSNode block, const char **broker_out) {
    const char *first_label = NULL;
    const char *last_label = NULL;
    uint32_t cc = ts_node_named_child_count(block);
    for (uint32_t i = 0; i < cc; i++) {
        TSNode ch = ts_node_named_child(block, i);
        if (strcmp(ts_node_type(ch), "string_lit") != 0) {
            continue;
        }
        TSNode lit = cbm_find_child_by_kind(ch, "template_literal");
        if (ts_node_is_null(lit)) {
            continue;
        }
        char *label = cbm_node_text(ctx->arena, lit, ctx->source);
        if (!label || !label[0]) {
            continue;
        }
        if (!first_label) {
            first_label = label;
        }
        last_label = label;
    }
    if (!first_label) {
        return NULL;
    }
    /* google_cloud_scheduler_job, aws_cloudwatch_event_rule (cron), etc. */
    if (strstr(first_label, "scheduler") || strstr(first_label, "schedule") ||
        strstr(first_label, "cron")) {
        if (broker_out) {
            *broker_out = "cloud_scheduler";
        }
        return last_label ? last_label : first_label;
    }
    return NULL;
}

static void scan_hcl_block_for_bindings(CBMExtractCtx *ctx, TSNode block) {
    const char *sources[MAX_INFRA_BINDINGS] = {NULL};
    const char *source_keys[MAX_INFRA_BINDINGS] = {NULL};
    int n_sources = 0;
    const char *targets[MAX_INFRA_BINDINGS] = {NULL};
    int n_targets = 0;

    TSNode body = hcl_block_body(block);
    uint32_t nc = ts_node_named_child_count(body);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_named_child(body, i);
        const char *ck = ts_node_type(child);

        if (strcmp(ck, "attribute") == 0) {
            TSNode key_node = ts_node_named_child(child, 0);
            TSNode val_node = ts_node_named_child(child, SKIP_ONE);
            if (ts_node_is_null(key_node) || ts_node_is_null(val_node)) {
                continue;
            }
            char *key = cbm_node_text(ctx->arena, key_node, ctx->source);
            if (!key) {
                continue;
            }

            char *val = extract_hcl_string_val(ctx->arena, val_node, ctx->source);
            if (!val || !val[0]) {
                continue;
            }

            if (is_source_key(key) && n_sources < MAX_INFRA_BINDINGS) {
                sources[n_sources] = val;
                source_keys[n_sources] = key;
                n_sources++;
            }
            if (is_target_key(key) && n_targets < MAX_INFRA_BINDINGS && strstr(val, "://")) {
                targets[n_targets++] = val;
            }
        } else if (strcmp(ck, "block") == 0) {
            scan_hcl_nested_block_targets(ctx, child, targets, &n_targets);
        }
    }

    /* Scheduler/cron jobs carry no topic/queue source key — the resource itself
     * is the source. If we found an invocation target (uri/http_target) but no
     * explicit source key, synthesize the source from the scheduler resource so
     * the job→endpoint binding (INFRA_MAPS) still forms. */
    if (n_sources == 0 && n_targets > 0) {
        const char *sched_broker = NULL;
        const char *sched_src = hcl_scheduler_source(ctx, block, &sched_broker);
        if (sched_src) {
            for (int ti = 0; ti < n_targets; ti++) {
                if (!targets[ti]) {
                    continue;
                }
                CBMInfraBinding ib = {
                    .source_name = sched_src,
                    .target_url = targets[ti],
                    .broker = sched_broker ? sched_broker : "cloud_scheduler",
                };
                cbm_infrabinding_push(&ctx->result->infra_bindings, ctx->arena, ib);
            }
            return;
        }
    }

    emit_infra_bindings(ctx, sources, source_keys, n_sources, targets, n_targets);
}

/* Handle YAML files: walk top-level block_mapping recursively */
static void handle_yaml_nested(CBMExtractCtx *ctx, TSNode node) {
    if (ctx->language != CBM_LANG_YAML) {
        return;
    }
    const char *kind = ts_node_type(node);
    if (strcmp(kind, "block_mapping") != 0) {
        return;
    }
    /* Only process root-level block_mapping (depth 0 or 1) */
    TSNode parent = ts_node_parent(node);
    if (ts_node_is_null(parent)) {
        walk_yaml_mapping(ctx, node, NULL);
    } else {
        const char *pk = ts_node_type(parent);
        if (strcmp(pk, "stream") == 0 || strcmp(pk, "document") == 0 ||
            strcmp(pk, "block_node") == 0) {
            walk_yaml_mapping(ctx, node, NULL);
        }
    }
}

// --- Main unified cursor walk ---

// Scan infra bindings for YAML/JSON/HCL languages.
static void scan_infra_bindings(CBMExtractCtx *ctx, TSNode node) {
    if (ctx->language == CBM_LANG_YAML || ctx->language == CBM_LANG_JSON) {
        const char *nk = ts_node_type(node);
        if (strcmp(nk, "block_sequence") == 0 || strcmp(nk, "block_mapping") == 0 ||
            strcmp(nk, "array") == 0 || strcmp(nk, "document") == 0) {
            scan_yaml_for_infra_bindings(ctx, node);
        }
    } else if (ctx->language == CBM_LANG_HCL) {
        if (strcmp(ts_node_type(node), "block") == 0) {
            scan_hcl_block_for_bindings(ctx, node);
        }
    }
}

// A node listed in spec->import_node_types is not automatically an import
// CONTEXT. Some entries are there so the IMPORT PASS can read them (C#'s
// namespace_declaration supplies namespace-name mapping), and some are outright
// grammar-name collisions with unrelated constructs (C#'s using_statement is the
// RAII block, not the using directive). Pushing SCOPE_IMPORT for those puts a
// whole file body behind inside_import, which both suppresses ordinary usage
// extraction there and routes every identifier through the ancestor-walking
// import-binding check. Decide per language.
static bool opens_import_scope(const CBMExtractCtx *ctx, TSNode node) {
    const char *kind = ts_node_type(node);
    switch (ctx->language) {
    case CBM_LANG_CSHARP:
        // cs_import_types lists namespace_declaration and using_statement for
        // the reasons above, so EVERY namespaced C# file ran its whole body with
        // inside_import=true. Upstream measured 92% of extract time in the
        // resulting ancestor walks on wide files (490 s for one 147 KB
        // dotnet/runtime JIT torture test) and +37% edges once the suppressed
        // usages came back. Only the using DIRECTIVE opens an import scope.
        return strcmp(kind, "using_directive") == 0 ||
               strcmp(kind, "namespace_use_declaration") == 0;
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
        if (strcmp(kind, "export_statement") == 0) {
            // An export is an import context only in its RE-EXPORT forms:
            // `export ... from 'mod'` (source field) or a bare specifier list
            // `export { a, b }` with no declaration. An export OF a declaration
            // must not put the declaration's body behind inside_import — that
            // suppresses usage edges for the type references in its signature.
            //
            // This is positive detection, replacing a kind blacklist that had to
            // enumerate every declaration form and missed the TS-only ones
            // (ambient_declaration, function_signature, module_declaration), so
            // declare-heavy code (.d.ts, `export namespace`) ran whole subtrees
            // as import context.
            if (!ts_node_is_null(ts_node_child_by_field_name(node, TS_FIELD("source")))) {
                return true;
            }
            return !ts_node_is_null(cbm_find_child_by_kind(node, "export_clause")) &&
                   ts_node_is_null(ts_node_child_by_field_name(node, TS_FIELD("declaration")));
        }
        return true; // import_statement / import / require / extends: unchanged
    default:
        return true;
    }
}

// Push scope markers for function, class, call, and import boundary nodes.
static void push_boundary_scopes(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec,
                                 WalkState *state, uint32_t depth) {
    if (spec->function_node_types && cbm_kind_in_set(node, spec->function_node_types)) {
        /* OCaml: a nested local `let x = e in ...` is itself a value_definition,
         * but the def walk does not descend into function bodies, so it emits no
         * node for it. Pushing a func scope here would attribute in-body calls to
         * that nodeless local binding — the CALLS edge then sources to neither a
         * Function nor the Module. Only the OUTERMOST value_definition pushes a
         * scope (none already on the stack), matching what the def walk extracts. */
        bool skip_nested = false;
        if (ctx->language == CBM_LANG_OCAML) {
            for (int i = 0; i < state->scope_top; i++) {
                if (state->scopes[i].kind == SCOPE_FUNC) {
                    skip_nested = true;
                    break;
                }
            }
        }
        if (!skip_nested) {
            const char *fqn = compute_func_qn(ctx, node, spec, state);
            if (fqn) {
                push_scope(state, SCOPE_FUNC, depth, fqn);
            }
        }
    } else if (spec->class_node_types && cbm_kind_in_set(node, spec->class_node_types)) {
        const char *cqn = compute_class_qn(ctx, node, state);
        if (cqn) {
            const int top = state->scope_top;
            push_scope(state, SCOPE_CLASS, depth, cqn);
            TSNode body = ts_node_child_by_field_name(node, TS_FIELD("body"));
            if (state->scope_top > top && !ts_node_is_null(body)) {
                state->scopes[top].until =
                    cbm_class_body_end(ctx, body, ctx->language, ctx->source);
            }
        }
    } else if (ctx->language == CBM_LANG_NIX && strcmp(ts_node_type(node), "binding") == 0 &&
               cbm_nix_binding_is_attrset_scope(node)) {
        /* Nix: a binding whose value is an attribute set is a named scope, exactly
         * as is_namespace_scope_kind treats it on the def side. Pushing it here is
         * what makes an in-body call source to `proj.file.setA.fn` rather than the
         * bare `proj.file.fn` that no node carries once defs are attrpath-qualified. */
        const char *cqn = compute_class_qn(ctx, node, state);
        if (cqn) {
            push_scope(state, SCOPE_CLASS, depth, cqn);
        }
    } else if (ctx->language == CBM_LANG_RUST && strcmp(ts_node_type(node), "impl_item") == 0) {
        TSNode type_node = ts_node_child_by_field_name(node, TS_FIELD("type"));
        if (!ts_node_is_null(type_node)) {
            char *type_name = cbm_node_text(ctx->arena, type_node, ctx->source);
            if (type_name && type_name[0]) {
                const char *tqn =
                    cbm_fqn_compute(ctx->arena, ctx->project, ctx->rel_path, type_name);
                push_scope(state, SCOPE_CLASS, depth, tqn);
            }
        }
    } else if (ctx->language == CBM_LANG_DART && strcmp(ts_node_type(node), "function_body") == 0) {
        /* Dart models a function as `function_signature` + `function_body` SIBLINGS
         * (the signature node does not contain the body). A scope pushed at the
         * signature never covers the body, so in-body calls source to the Module.
         * Push the function scope at the BODY using the preceding signature
         * sibling's QN, so the body's children attribute to the function. */
        TSNode prev = ts_node_prev_sibling(node);
        while (!ts_node_is_null(prev) && strcmp(ts_node_type(prev), "function_signature") != 0 &&
               strcmp(ts_node_type(prev), "method_signature") != 0) {
            prev = ts_node_prev_sibling(prev);
        }
        if (!ts_node_is_null(prev)) {
            const char *fqn = compute_func_qn(ctx, prev, spec, state);
            if (fqn) {
                push_scope(state, SCOPE_FUNC, depth, fqn);
            }
        }
    }

    if (spec->call_node_types && cbm_kind_in_set(node, spec->call_node_types)) {
        push_scope(state, SCOPE_CALL, depth, NULL);
    }
    if (spec->import_node_types && cbm_kind_in_set(node, spec->import_node_types) &&
        opens_import_scope(ctx, node)) {
        push_scope(state, SCOPE_IMPORT, depth, NULL);
    }
    /* Loop / branch nesting for bottleneck metrics. Loops are gated on named
     * nodes so anonymous `for`/`while` keyword tokens don't count. A loop is NOT
     * also counted as a branch (many specs list loops in branching_node_types,
     * but a loop is not a base-case guard for the unguarded-recursion signal). */
    if (ts_node_is_named(node) && cbm_is_loop_node_type(ts_node_type(node))) {
        push_scope(state, SCOPE_LOOP, depth, NULL);
    } else if (spec->branching_node_types && cbm_kind_in_set(node, spec->branching_node_types)) {
        push_scope(state, SCOPE_BRANCH, depth, NULL);
    }
    py_bind_scope_parameters(ctx, node, state, depth);
    amd_track_bindings(ctx, node, state, depth);
}

void cbm_extract_unified(CBMExtractCtx *ctx) {
    const CBMLangSpec *spec = cbm_lang_spec(ctx->language);
    if (!spec) {
        return;
    }

    bool owns_usage_dedup = cbm_usage_dedup_begin(ctx);
    TSTreeCursor cursor = ts_tree_cursor_new(ctx->root);
    WalkState state;
    memset(&state, 0, sizeof(state));
    state.py_param_slots = state.inline_py_param_slots;
    state.py_param_slot_capacity = INLINE_PY_PARAM_SLOTS;
    state.py_param_stack = state.inline_py_param_stack;
    state.py_param_stack_capacity = INLINE_PY_PARAM_STACK;

    JsBindings js_bindings = {};
    js_bindings.current = -1;
    js_bindings.enabled = amd_js_walk(ctx->language);

    uint32_t depth = 0;
    uint32_t max_depth = 0;
    uint32_t visited = 0;
    /* ancestors[d] is the node last visited at depth d, so ancestors[depth - 1]
     * is the current node's parent: the chain costs one store per node, where
     * ts_node_parent costs a descent from the root. Sized by tree depth. */
    uint32_t ancestors_cap = WALK_ANCESTORS_INITIAL;
    TSNode *ancestors = (TSNode *)malloc((size_t)ancestors_cap * sizeof(*ancestors));
#ifdef CBM_ENABLE_TEST_SEAMS
    /* CBM_TEST_WALK_BUDGET_NODES=<n>: the budget is "spent" after n nodes,
     * no real timing involved. */
    uint32_t seam_budget_nodes = 0;
    {
        const char *seam = getenv("CBM_TEST_WALK_BUDGET_NODES");
        if (seam && seam[0]) {
            seam_budget_nodes = (uint32_t)strtoul(seam, NULL, 10);
        }
    }
#endif

    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        visited++;
        /* Every 1024 nodes: reading the thread CPU clock per node would cost
         * more than the walk it guards. What was extracted so far is kept. */
        if (ctx->walk_deadline_cpu_ns != 0 && (visited & (uint32_t)WALK_BUDGET_CHECK_MASK) == 0 &&
            cbm_thread_cpu_time_ns() > ctx->walk_deadline_cpu_ns) {
            ctx->walk_budget_exhausted = true;
            break;
        }
#ifdef CBM_ENABLE_TEST_SEAMS
        if (seam_budget_nodes != 0 && visited > seam_budget_nodes) {
            ctx->walk_budget_exhausted = true;
            break;
        }
#endif

        if (ancestors && depth >= ancestors_cap) {
            uint32_t grown_cap = ancestors_cap * 2;
            TSNode *grown = (TSNode *)realloc(ancestors, (size_t)grown_cap * sizeof(*ancestors));
            if (grown) {
                ancestors = grown;
                ancestors_cap = grown_cap;
            } else {
                /* Out of memory: handlers fall back to ts_node_parent. */
                free(ancestors);
                ancestors = NULL;
            }
        }
        if (ancestors) {
            ancestors[depth] = node;
            state.parent = depth > 0 ? ancestors[depth - 1] : TSNode{};
        }
        state.parent_known = ancestors != NULL;

        pop_expired_scopes(&state, depth);
        recompute_state(&state, ctx->module_qn, ts_node_start_byte(node));

        handle_string_constants(ctx, node, &state);
        handle_url_builders(ctx, node, &state);
        int first_call = ctx->result->calls.count;
        handle_calls(ctx, node, spec, &state);
        js_track_bindings(ctx, &js_bindings, node, &state, depth, first_call);
        handle_usages(ctx, node, spec, &state);
        handle_throws(ctx, node, spec, &state);
        handle_readwrites(ctx, node, spec, &state);
        handle_type_refs(ctx, node, spec, &state);
        handle_env_accesses(ctx, node, spec, &state);
        handle_type_assigns(ctx, node, spec, &state);
        handle_string_refs(ctx, node, &state);
        handle_yaml_nested(ctx, node);
        scan_infra_bindings(ctx, node);

        push_boundary_scopes(ctx, node, spec, &state, depth);

        if (ts_tree_cursor_goto_first_child(&cursor)) {
            depth++;
            if (depth > max_depth) {
                max_depth = depth;
            }
            continue;
        }
        if (ts_tree_cursor_goto_next_sibling(&cursor)) {
            continue;
        }
        bool found = false;
        while (ts_tree_cursor_goto_parent(&cursor)) {
            depth--;
            if (ts_tree_cursor_goto_next_sibling(&cursor)) {
                found = true;
                break;
            }
        }
        if (!found) {
            break;
        }
    }

    /* The node that tripped the budget was counted but never handled. */
    ctx->walk_nodes_visited = ctx->walk_budget_exhausted ? visited - 1 : visited;
    ctx->walk_max_depth = max_depth;
    js_flag_local_calls(ctx, &js_bindings);
    js_bindings_free(&js_bindings);
    free(ancestors);
    ts_tree_cursor_delete(&cursor);
    cbm_usage_dedup_end(ctx, owns_usage_dedup);
}
