/*
 * test_go_lsp.c — Tests for Go LSP type-aware call resolution.
 *
 * Ports from internal/cbm/lsp_test.go (49 tests).
 * Categories:
 *   - Single-file: param type inference, return type propagation, method chaining,
 *     multi-return, channels, range, type switch, closures, composites, builtins,
 *     type assertions, embedding, interfaces, generics, stdlib, diagnostics, etc.
 *   - Cross-file: method dispatch, return type chains, interface dispatch,
 *     field chains, map index, stdlib interfaces
 */
#include "test_framework.h"
#include "cbm.h"
#include "lsp/go_lsp.h"
#include "pipeline/lsp_resolve.h"

/* ── Helpers ───────────────────────────────────────────────────── */

/* Extract a Go file using cbm_extract_file (runs single-file LSP internally) */
static CBMFileResult *extract_go(const char *source) {
    return cbm_extract_file(source, (int)strlen(source), CBM_LANG_GO, "test", "main.go", 0, NULL,
                            NULL);
}

/* Search resolved_calls for a match where caller contains callerSub
 * and callee contains calleeSub. Returns index or -1. */
static int find_resolved(const CBMFileResult *r, const char *callerSub, const char *calleeSub) {
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, callerSub) && rc->callee_qn &&
            strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

/* Assert that a resolved call exists. Returns the index. */
static int require_resolved(const CBMFileResult *r, const char *callerSub, const char *calleeSub) {
    int idx = find_resolved(r, callerSub, calleeSub);
    if (idx < 0) {
        printf("  MISSING resolved call: caller~%s -> callee~%s (have %d)\n", callerSub, calleeSub,
               r->resolved_calls.count);
        for (int i = 0; i < r->resolved_calls.count; i++) {
            const CBMResolvedCall *rc = &r->resolved_calls.items[i];
            printf("    %s -> %s [%s %.2f]\n", rc->caller_qn ? rc->caller_qn : "(null)",
                   rc->callee_qn ? rc->callee_qn : "(null)", rc->strategy ? rc->strategy : "(null)",
                   rc->confidence);
        }
    }
    return idx;
}

/* Count resolved calls matching pattern */
static int count_resolved(const CBMFileResult *r, const char *callerSub, const char *calleeSub) {
    int n = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, callerSub) && rc->callee_qn &&
            strstr(rc->callee_qn, calleeSub))
            n++;
    }
    return n;
}

/* Search cross-file resolved calls array */
static int find_resolved_arr(const CBMResolvedCallArray *arr, const char *callerSub,
                             const char *calleeSub) {
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, callerSub) && rc->callee_qn &&
            strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

static int find_resolved_arr_confident(const CBMResolvedCallArray *arr, const char *callerSub,
                                       const char *calleeSub) {
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (rc->confidence > 0 && rc->caller_qn && strstr(rc->caller_qn, callerSub) &&
            rc->callee_qn && strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

/* ── Category 1: Parameter type inference ──────────────────────── */

TEST(golsp_param_type_simple) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Database struct{}\n\n"
                                  "func (d *Database) Query(sql string) string { return \"\" }\n\n"
                                  "func doWork(db *Database) {\n\tdb.Query(\"SELECT 1\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "Query"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_param_type_multi) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Logger struct{}\ntype Config struct{}\n\n"
                                  "func (l *Logger) Info(msg string) {}\n"
                                  "func (c *Config) Get(key string) string { return \"\" }\n\n"
                                  "func setup(log *Logger, cfg *Config) {\n"
                                  "\tlog.Info(\"starting\")\n\tcfg.Get(\"port\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "setup", "Info"), 0);
    ASSERT_GTE(require_resolved(r, "setup", "Get"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 2: Return type propagation ───────────────────────── */

TEST(golsp_return_type) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type File struct{}\n\n"
                   "func (f *File) Read(buf []byte) int { return 0 }\n"
                   "func Open(path string) *File { return nil }\n\n"
                   "func doRead() {\n\tf := Open(\"/tmp/test\")\n\tf.Read(nil)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doRead", "Read"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_return_type_chain) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Builder struct{}\ntype Result struct{}\n\n"
                   "func (b *Builder) Build() *Result { return nil }\n"
                   "func (r *Result) String() string { return \"\" }\n"
                   "func NewBuilder() *Builder { return nil }\n\n"
                   "func doChain() {\n\tb := NewBuilder()\n\tr := b.Build()\n\tr.String()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doChain", "Build"), 0);
    ASSERT_GTE(require_resolved(r, "doChain", "String"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 3: Method chaining ───────────────────────────────── */

TEST(golsp_method_chaining) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Query struct{}\n\n"
                   "func (q *Query) Where(cond string) *Query { return q }\n"
                   "func (q *Query) Limit(n int) *Query { return q }\n"
                   "func (q *Query) Execute() int { return 0 }\n"
                   "func NewQuery() *Query { return nil }\n\n"
                   "func doQuery() {\n\tNewQuery().Where(\"x=1\").Limit(10).Execute()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doQuery", "Where"), 0);
    ASSERT_GTE(require_resolved(r, "doQuery", "Limit"), 0);
    ASSERT_GTE(require_resolved(r, "doQuery", "Execute"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 4: Multi-return ──────────────────────────────────── */

TEST(golsp_multi_return) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Conn struct{}\n\n"
                   "func (c *Conn) Close() error { return nil }\n"
                   "func Dial(addr string) (*Conn, error) { return nil, nil }\n\n"
                   "func doConnect() {\n\tc, _ := Dial(\"localhost\")\n\tc.Close()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doConnect", "Close"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 5: Channel receive ───────────────────────────────── */

TEST(golsp_channel_receive) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Event struct{}\n\n"
                   "func (e *Event) Process() {}\n\n"
                   "func handleEvents(ch chan *Event) {\n\te := <-ch\n\te.Process()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "handleEvents", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 6: Range variables ───────────────────────────────── */

TEST(golsp_range_slice) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type User struct{}\n\n"
                                  "func (u *User) Name() string { return \"\" }\n\n"
                                  "func listNames(users []*User) {\n"
                                  "\tfor _, u := range users {\n\t\tu.Name()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "listNames", "Name"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_range_map) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Service struct{}\n\n"
                                  "func (s *Service) Start() {}\n\n"
                                  "func startAll(services map[string]*Service) {\n"
                                  "\tfor _, svc := range services {\n\t\tsvc.Start()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "startAll", "Start"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 7: Type switch ───────────────────────────────────── */

TEST(golsp_type_switch) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Dog struct{}\ntype Cat struct{}\n\n"
                                  "func (d *Dog) Speak() string { return \"woof\" }\n"
                                  "func (c *Cat) Speak() string { return \"meow\" }\n\n"
                                  "func describe(animal interface{}) {\n"
                                  "\tswitch a := animal.(type) {\n"
                                  "\tcase *Dog:\n\t\ta.Speak()\n"
                                  "\tcase *Cat:\n\t\ta.Speak()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    int n = count_resolved(r, "describe", "Speak");
    ASSERT_GT(n, 0);
    /* Verify strategy is type_dispatch */
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, "describe") && rc->callee_qn &&
            strstr(rc->callee_qn, "Speak") && rc->confidence > 0) {
            ASSERT_STR_EQ(rc->strategy, "lsp_type_dispatch");
        }
    }
    cbm_free_result(r);
    PASS();
}

/* ── Category 8: Closures ──────────────────────────────────────── */

TEST(golsp_closure) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Database struct{}\n\n"
                                  "func (db *Database) Query() {}\n\n"
                                  "func startWorker(db *Database) {\n"
                                  "\tgo func() {\n\t\tdb.Query()\n\t}()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "startWorker", "Query"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 9: Composite literals ────────────────────────────── */

TEST(golsp_composite_literal) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Config struct{}\n\n"
                                  "func (c *Config) Validate() bool { return true }\n\n"
                                  "func makeConfig() {\n\tc := &Config{}\n\tc.Validate()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "makeConfig", "Validate"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_composite_literal_direct) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Handler struct{}\n\n"
                                  "func (h *Handler) ServeHTTP() {}\n\n"
                                  "func serve() {\n\t(&Handler{}).ServeHTTP()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "serve", "ServeHTTP"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 10: Builtins (make) ──────────────────────────────── */

TEST(golsp_make_slice) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Item struct{}\n\n"
                   "func (it *Item) Process() {}\n\n"
                   "func work() {\n\titems := make([]*Item, 0)\n\titems[0].Process()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "work", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 11: Type assertions ──────────────────────────────── */

TEST(golsp_type_assertion) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Writer struct{}\n\n"
                   "func (w *Writer) Write(data []byte) int { return 0 }\n\n"
                   "func writeData(x interface{}) {\n\tw := x.(*Writer)\n\tw.Write(nil)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "writeData", "Write"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 12: Struct embedding ─────────────────────────────── */

TEST(golsp_struct_embedding) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Base struct{}\n\n"
                                  "func (b *Base) Save() {}\n\n"
                                  "type Extended struct {\n\tBase\n}\n\n"
                                  "func persist(e *Extended) {\n\te.Save()\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "persist", "Save");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_embed_dispatch");
    cbm_free_result(r);
    PASS();
}

/* ── Category 13: Interface dispatch ───────────────────────────── */

TEST(golsp_interface_dispatch) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Writer interface {\n\tWrite(data []byte) int\n}\n\n"
                                  "func writeAll(w Writer) {\n\tw.Write(nil)\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "writeAll", "Write");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_interface_dispatch");
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence <= 0.90f);
    cbm_free_result(r);
    PASS();
}

/* ── Category 14-15: Generics ──────────────────────────────────── */

TEST(golsp_explicit_generics) {
    CBMFileResult *r = extract_go(
        "package main\n\n"
        "type User struct{}\nfunc (u User) Name() string { return \"\" }\n\n"
        "type Result struct{}\nfunc (r Result) Value() int { return 0 }\n\n"
        "func Filter[T any, U any](s []T, pred func(T) bool) []U {\n\treturn nil\n}\n\n"
        "func Transform[T any, R any](input T, f func(T) R) R {\n\treturn f(input)\n}\n\n"
        "func main() {\n"
        "\tvar users []User\n"
        "\tu := Filter[User, User](users, nil)\n"
        "\t_ = u\n\n"
        "\tr := Transform[User, Result](users[0], func(u User) Result { return Result{} })\n"
        "\tr.Value()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "main", "Filter"), 0);
    ASSERT_GTE(require_resolved(r, "main", "Transform"), 0);
    ASSERT_GTE(require_resolved(r, "main", "Value"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_implicit_generics) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type User struct{}\nfunc (u User) Name() string { return \"\" }\n\n"
                   "func Filter[T any](s []T, pred func(T) bool) []T { return nil }\n\n"
                   "func main() {\n"
                   "\tvar users []User\n"
                   "\tresult := Filter(users, func(u User) bool { return true })\n"
                   "\tfor _, u := range result {\n\t\tu.Name()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "main", "Filter"), 0);
    ASSERT_GTE(require_resolved(r, "main", "Name"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Return types + param names ────────────────────────────────── */

TEST(golsp_return_types_extracted) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Foo struct{}\n\n"
                                  "func GetFoo() *Foo { return nil }\n"
                                  "func Multi() (int, error) { return 0, nil }\n");
    ASSERT_NOT_NULL(r);
    /* Verify that return_types are populated on definitions */
    int found_getfoo = 0, found_multi = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "GetFoo") == 0) {
            found_getfoo = 1;
            /* return_type should contain "Foo" or "*Foo" */
            ASSERT_NOT_NULL(r->defs.items[i].return_type);
        }
        if (strcmp(r->defs.items[i].name, "Multi") == 0) {
            found_multi = 1;
        }
    }
    ASSERT_TRUE(found_getfoo);
    ASSERT_TRUE(found_multi);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_param_names_extracted) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "func Process(name string, count int, verbose bool) {}\n");
    ASSERT_NOT_NULL(r);
    /* Verify param_names on the Process def */
    int found = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "Process") == 0) {
            found = 1;
            /* param_names should be populated in signature */
            ASSERT_NOT_NULL(r->defs.items[i].signature);
        }
    }
    ASSERT_TRUE(found);
    cbm_free_result(r);
    PASS();
}

/* ── Direct function calls ─────────────────────────────────────── */

TEST(golsp_direct_func_call) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "func helper() int { return 42 }\n\n"
                                  "func caller() {\n\thelper()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "caller", "helper"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Stdlib integration ────────────────────────────────────────── */

TEST(golsp_stdlib_os_open) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "import \"os\"\n\n"
                                  "func readFile(path string) {\n"
                                  "\tf, _ := os.Open(path)\n\tf.Close()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "readFile", "os.Open"), 0);
    ASSERT_GTE(require_resolved(r, "readFile", "Close"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_stdlib_fmt_sprintf) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "import \"fmt\"\n\n"
                                  "func format(name string) string {\n"
                                  "\treturn fmt.Sprintf(\"hello %s\", name)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "format", "fmt.Sprintf"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Golden regression tests (WS9) ─────────────────────────────── */

/* Golden: a method call on a struct *value* parameter resolves to the
 * struct's method. Mirrors golsp_param_type_simple / golsp_pointer_value_receivers
 * but with a value (non-pointer) receiver. Robust: substring-asserts the call
 * resolved at all, not a brittle exact QN. */
TEST(golsp_golden_method_on_value) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Greeter struct{}\n\n"
                                  "func (g Greeter) Hello() string { return \"hi\" }\n\n"
                                  "func run(g Greeter) {\n\tg.Hello()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "run", "Hello"), 0);
    cbm_free_result(r);
    PASS();
}

/* Golden: a package-qualified stdlib call (fmt.Println) resolves. Mirrors
 * golsp_stdlib_fmt_sprintf exactly; fmt.Println is a stable stdlib symbol. */
TEST(golsp_golden_fmt_println) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "import \"fmt\"\n\n"
                                  "func emit(msg string) {\n"
                                  "\tfmt.Println(msg)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "emit", "fmt.Println"), 0);
    cbm_free_result(r);
    PASS();
}

/* Golden: a call to a same-file top-level function resolves with positive
 * confidence. Mirrors golsp_direct_func_call and adds the confidence>0 check
 * used by golsp_variadic_args. A direct same-package func call is the most
 * basic resolution and is definitely supported. */
TEST(golsp_golden_same_file_func) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "func add(a int, b int) int { return a + b }\n\n"
                                  "func compute() int {\n\treturn add(1, 2)\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "compute", "add");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0);
    cbm_free_result(r);
    PASS();
}

/* ── Select receive ────────────────────────────────────────────── */

TEST(golsp_select_receive) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Msg struct{}\n\n"
                                  "func (m *Msg) Process() {}\n\n"
                                  "func worker(ch chan *Msg, done chan bool) {\n"
                                  "\tselect {\n\tcase msg := <-ch:\n\t\tmsg.Process()\n"
                                  "\tcase <-done:\n\t\treturn\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "worker", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Struct field access ───────────────────────────────────────── */

TEST(golsp_struct_field_access) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type User struct {\n\tName    string\n\tAge     int\n\tProfile *Profile\n}\n\n"
                   "type Profile struct {\n\tBio string\n}\n\n"
                   "func (p *Profile) Summary() string { return \"\" }\n\n"
                   "func showUser(u *User) {\n\t_ = u.Name\n\tp := u.Profile\n\tp.Summary()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "showUser", "Summary"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Pointer/value receivers ───────────────────────────────────── */

TEST(golsp_pointer_value_receivers) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Conn struct{}\n\n"
                                  "func (c *Conn) Close() {}\n"
                                  "func (c Conn) Status() string { return \"\" }\n\n"
                                  "func usePointer(c *Conn) {\n\tc.Close()\n\tc.Status()\n}\n\n"
                                  "func useValue(c Conn) {\n\tc.Status()\n\tc.Close()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "usePointer", "Close"), 0);
    ASSERT_GTE(require_resolved(r, "usePointer", "Status"), 0);
    ASSERT_GTE(require_resolved(r, "useValue", "Status"), 0);
    ASSERT_GTE(require_resolved(r, "useValue", "Close"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Diagnostics ───────────────────────────────────────────────── */

TEST(golsp_diagnostics) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "import \"unknownpkg\"\n\n"
                                  "func doStuff() {\n"
                                  "\tunknownpkg.Foo()\n\tx := getUnknown()\n\tx.Bar()\n}\n");
    ASSERT_NOT_NULL(r);
    /* Should have at least one diagnostic (confidence==0, reason non-null) */
    int diag_count = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->confidence == 0 && rc->reason != NULL && strlen(rc->reason) > 0) {
            diag_count++;
            ASSERT_STR_EQ(rc->strategy, "lsp_unresolved");
        }
    }
    ASSERT_GT(diag_count, 0);
    cbm_free_result(r);
    PASS();
}

/* ── Variadic args ─────────────────────────────────────────────── */

TEST(golsp_variadic_args) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Logger struct{}\n\n"
                                  "func (l *Logger) Info(msg string) {}\n\n"
                                  "func logAll(loggers ...*Logger) {\n"
                                  "\tfor _, l := range loggers {\n\t\tl.Info(\"hello\")\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "logAll", "Info");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0);
    cbm_free_result(r);
    PASS();
}

/* ── Named returns ─────────────────────────────────────────────── */

TEST(golsp_named_returns) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Conn struct{}\n\n"
                                  "func (c *Conn) Close() {}\n\n"
                                  "func open() (conn *Conn, err error) {\n"
                                  "\tconn = &Conn{}\n\tconn.Close()\n\treturn\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "open", "Close");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0);
    cbm_free_result(r);
    PASS();
}

/* ── Type alias ────────────────────────────────────────────────── */

TEST(golsp_type_alias) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Base struct{}\n\n"
                                  "func (b *Base) DoWork() {}\n\n"
                                  "type Alias = Base\n\n"
                                  "func useAlias(a *Alias) {\n\ta.DoWork()\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "useAlias", "DoWork");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0);
    cbm_free_result(r);
    PASS();
}

/* ── Interface satisfaction (single implementer) ───────────────── */

TEST(golsp_interface_satisfaction) {
    CBMFileResult *r = extract_go(
        "package main\n\n"
        "type DataProcessor interface {\n"
        "\tProcessChunk(data []byte) (int, error)\n"
        "\tFinalize() error\n}\n\n"
        "type MyProcessor struct{}\n\n"
        "func (p *MyProcessor) ProcessChunk(data []byte) (int, error) { return 0, nil }\n"
        "func (p *MyProcessor) Finalize() error { return nil }\n\n"
        "func runProcessor(dp DataProcessor) {\n"
        "\tdp.ProcessChunk([]byte(\"hello\"))\n"
        "\tdp.Finalize()\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = find_resolved(r, "runProcessor", "ProcessChunk");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_interface_resolve");
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence >= 0.89f);

    int idx2 = find_resolved(r, "runProcessor", "Finalize");
    ASSERT_GTE(idx2, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx2].strategy, "lsp_interface_resolve");
    cbm_free_result(r);
    PASS();
}

/* ── Package-level var/const ───────────────────────────────────── */

TEST(golsp_package_level_var) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Database struct{}\n\n"
                                  "func (d *Database) Query(sql string) string { return \"\" }\n\n"
                                  "func NewDatabase() *Database { return &Database{} }\n\n"
                                  "var db = NewDatabase()\n\n"
                                  "func handler() {\n\tdb.Query(\"SELECT 1\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "handler", "Query"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_package_level_const) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Logger struct{}\n\n"
                                  "func (l *Logger) Info(msg string) {}\n\n"
                                  "func NewLogger() *Logger { return &Logger{} }\n\n"
                                  "var logger = NewLogger()\n\n"
                                  "func doWork() {\n\tlogger.Info(\"starting\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "Info"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── If-init ───────────────────────────────────────────────────── */

TEST(golsp_if_init) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type MyError struct{}\n\n"
                                  "func (e *MyError) Error() string { return \"\" }\n"
                                  "func (e *MyError) Code() int { return 0 }\n\n"
                                  "func getError() *MyError { return nil }\n\n"
                                  "func handle() {\n"
                                  "\tif err := getError(); err != nil {\n\t\terr.Code()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "handle", "Code"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Embedded field promotion ──────────────────────────────────── */

TEST(golsp_embedded_field_promotion) {
    CBMFileResult *r = extract_go(
        "package main\n\n"
        "type Inner struct {\n\tName string\n}\n\n"
        "type Outer struct {\n\tInner\n}\n\n"
        "type Processor struct{}\n\n"
        "func (p *Processor) Process(name string) {}\n\n"
        "func doWork() {\n\to := &Outer{}\n\tp := &Processor{}\n\tp.Process(o.Name)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── For-init ──────────────────────────────────────────────────── */

TEST(golsp_for_init) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Counter struct{}\n\n"
                   "func (c *Counter) Value() int { return 0 }\n\n"
                   "func NewCounter() *Counter { return &Counter{} }\n\n"
                   "func loop() {\n"
                   "\tfor c := NewCounter(); c.Value() < 10; {\n\t\tc.Value()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "loop", "Value"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Type conversion ───────────────────────────────────────────── */

TEST(golsp_type_conversion) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type MyString string\n\n"
                                  "func (s MyString) Upper() string { return \"\" }\n\n"
                                  "func convert() {\n\ts := MyString(\"hello\")\n\ts.Upper()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "convert", "Upper"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Multi-name var ────────────────────────────────────────────── */

TEST(golsp_multi_name_var) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Config struct{}\n\n"
                   "func (c *Config) Get(key string) string { return \"\" }\n\n"
                   "var cfg1, cfg2 *Config\n\n"
                   "func readConfig() {\n\tcfg1.Get(\"port\")\n\tcfg2.Get(\"host\")\n}\n");
    ASSERT_NOT_NULL(r);
    int n = count_resolved(r, "readConfig", "Get");
    ASSERT_GTE(n, 2);
    cbm_free_result(r);
    PASS();
}

/* ── Switch init ───────────────────────────────────────────────── */

TEST(golsp_switch_init) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Validator struct{}\n\n"
                                  "func (v *Validator) Check() bool { return true }\n\n"
                                  "func NewValidator() *Validator { return &Validator{} }\n\n"
                                  "func validate() {\n"
                                  "\tswitch v := NewValidator(); v.Check() {\n"
                                  "\tcase true:\n\t\tv.Check()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "validate", "Check"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Interface method dispatch (single file) ───────────────────── */

TEST(golsp_interface_method_single_file) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Binder interface {\n\tBind(target any) error\n}\n\n"
                   "type DefaultBinder struct{}\n\n"
                   "func (d *DefaultBinder) Bind(target any) error { return nil }\n\n"
                   "func process(b Binder) {\n\tb.Bind(\"hello\")\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = find_resolved(r, "process", "Bind");
    ASSERT_GTE(idx, 0);
    const char *s = r->resolved_calls.items[idx].strategy;
    ASSERT_TRUE(strcmp(s, "lsp_interface_resolve") == 0 ||
                strcmp(s, "lsp_interface_dispatch") == 0);
    cbm_free_result(r);
    PASS();
}

/* ── Interface method dispatch (field chain) ───────────────────── */

TEST(golsp_interface_method_field_chain) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Binder interface {\n\tBind(target any) error\n}\n\n"
                   "type DefaultBinder struct{}\n"
                   "func (d *DefaultBinder) Bind(target any) error { return nil }\n\n"
                   "type App struct {\n\tBinder Binder\n}\n\n"
                   "type Context struct {\n\tapp *App\n}\n\n"
                   "func (c *Context) process() {\n\tc.app.Binder.Bind(\"hello\")\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = find_resolved(r, "process", "Bind");
    ASSERT_GTE(idx, 0);
    const char *s = r->resolved_calls.items[idx].strategy;
    ASSERT_TRUE(strcmp(s, "lsp_interface_resolve") == 0 ||
                strcmp(s, "lsp_interface_dispatch") == 0);
    cbm_free_result(r);
    PASS();
}

/* ── Cross-file tests (use cbm_run_go_lsp_cross directly) ──────── */

TEST(golsp_crossfile_method_dispatch) {
    const char *source = "package main\n\n"
                         "import \"myapp/db\"\n\n"
                         "func doQuery() {\n"
                         "\tconn := db.Connect(\"localhost\")\n"
                         "\tconn.Query(\"SELECT 1\")\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.doQuery",
         .short_name = "doQuery",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/db.Connect",
         .short_name = "Connect",
         .label = "Function",
         .def_module_qn = "myapp/db",
         .return_types = "*Conn"},
        {.qualified_name = "myapp/db.Conn",
         .short_name = "Conn",
         .label = "Type",
         .def_module_qn = "myapp/db"},
        {.qualified_name = "myapp/db.Conn.Query",
         .short_name = "Query",
         .label = "Method",
         .receiver_type = "myapp/db.Conn",
         .def_module_qn = "myapp/db"},
    };
    const char *imp_names[] = {"db"};
    const char *imp_qns[] = {"myapp/db"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 4, imp_names,
                         imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "doQuery", "Connect"), 0);
    int idx = find_resolved_arr(&out, "doQuery", "Query");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out.items[idx].strategy, "lsp_type_dispatch");

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_return_type_chain) {
    const char *source = "package main\n\n"
                         "import \"myapp/repo\"\n\n"
                         "func showUser() {\n"
                         "\tuser := repo.GetUser(1)\n"
                         "\tuser.Name()\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.showUser",
         .short_name = "showUser",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/repo.GetUser",
         .short_name = "GetUser",
         .label = "Function",
         .def_module_qn = "myapp/repo",
         .return_types = "*User"},
        {.qualified_name = "myapp/repo.User",
         .short_name = "User",
         .label = "Type",
         .def_module_qn = "myapp/repo"},
        {.qualified_name = "myapp/repo.User.Name",
         .short_name = "Name",
         .label = "Method",
         .receiver_type = "myapp/repo.User",
         .def_module_qn = "myapp/repo"},
    };
    const char *imp_names[] = {"repo"};
    const char *imp_qns[] = {"myapp/repo"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 4, imp_names,
                         imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "showUser", "Name"), 0);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_interface_dispatch) {
    const char *source = "package main\n\n"
                         "import \"myapp/svc\"\n\n"
                         "func handler(b svc.Binder) {\n\tb.Bind(\"data\")\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.handler",
         .short_name = "handler",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/svc.Binder",
         .short_name = "Binder",
         .label = "Interface",
         .def_module_qn = "myapp/svc",
         .is_interface = true},
        {.qualified_name = "myapp/svc.DefaultBinder",
         .short_name = "DefaultBinder",
         .label = "Type",
         .def_module_qn = "myapp/svc"},
        {.qualified_name = "myapp/svc.DefaultBinder.Bind",
         .short_name = "Bind",
         .label = "Method",
         .receiver_type = "myapp/svc.DefaultBinder",
         .def_module_qn = "myapp/svc"},
    };
    const char *imp_names[] = {"svc"};
    const char *imp_qns[] = {"myapp/svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 4, imp_names,
                         imp_qns, 1, NULL, &out);

    int idx = find_resolved_arr_confident(&out, "handler", "Bind");
    ASSERT_GTE(idx, 0);
    const char *s = out.items[idx].strategy;
    ASSERT_TRUE(strcmp(s, "lsp_interface_resolve") == 0 ||
                strcmp(s, "lsp_interface_dispatch") == 0);

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_interface_field_chain) {
    const char *source = "package main\n\n"
                         "import \"myapp/echo\"\n\n"
                         "type Context struct {\n\techo *echo.Echo\n}\n\n"
                         "func (c *Context) process() {\n\tc.echo.Binder.Bind(\"hello\")\n}\n";

    /* The walked file's struct carries its fields as the pipeline folds them
     * (pxc_attach_cpp_fields): every route reads a struct's fields from its
     * definition (upstream a1c00342). */
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.Context",
         .short_name = "Context",
         .label = "Type",
         .def_module_qn = "test.main",
         .field_defs = "echo:*echo.Echo"},
        {.qualified_name = "test.main.Context.process",
         .short_name = "process",
         .label = "Method",
         .receiver_type = "test.main.Context",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/echo.Echo",
         .short_name = "Echo",
         .label = "Type",
         .def_module_qn = "myapp/echo",
         .field_defs = "Binder:Binder"},
        {.qualified_name = "myapp/echo.Binder",
         .short_name = "Binder",
         .label = "Interface",
         .def_module_qn = "myapp/echo",
         .is_interface = true},
        {.qualified_name = "myapp/echo.DefaultBinder",
         .short_name = "DefaultBinder",
         .label = "Type",
         .def_module_qn = "myapp/echo"},
        {.qualified_name = "myapp/echo.DefaultBinder.Bind",
         .short_name = "Bind",
         .label = "Method",
         .receiver_type = "myapp/echo.DefaultBinder",
         .def_module_qn = "myapp/echo"},
    };
    const char *imp_names[] = {"echo"};
    const char *imp_qns[] = {"myapp/echo"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 6, imp_names,
                         imp_qns, 1, NULL, &out);

    int idx = find_resolved_arr_confident(&out, "process", "Bind");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(out.items[idx].confidence >= 0.8f);

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_map_index) {
    const char *source = "package main\n\n"
                         "import \"myapp/echo\"\n\n"
                         "func dispatch(vhosts map[string]*echo.Echo, host string) {\n"
                         "\tif vh, ok := vhosts[host]; ok {\n"
                         "\t\tvh.ServeHTTP(nil, nil)\n\t}\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.dispatch",
         .short_name = "dispatch",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/echo.Echo",
         .short_name = "Echo",
         .label = "Type",
         .def_module_qn = "myapp/echo"},
        {.qualified_name = "myapp/echo.Echo.ServeHTTP",
         .short_name = "ServeHTTP",
         .label = "Method",
         .receiver_type = "myapp/echo.Echo",
         .def_module_qn = "myapp/echo"},
    };
    const char *imp_names[] = {"echo"};
    const char *imp_qns[] = {"myapp/echo"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 3, imp_names,
                         imp_qns, 1, NULL, &out);

    int idx = find_resolved_arr_confident(&out, "dispatch", "ServeHTTP");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out.items[idx].strategy, "lsp_type_dispatch");

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_stdlib_interface) {
    const char *source = "package main\n\n"
                         "import \"context\"\n\n"
                         "func process(ctx context.Context) {\n"
                         "\t<-ctx.Done()\n\tctx.Err()\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.process",
         .short_name = "process",
         .label = "Function",
         .def_module_qn = "test.main"},
    };
    const char *imp_names[] = {"context"};
    const char *imp_qns[] = {"context"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 1, imp_names,
                         imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr_confident(&out, "process", "Done"), 0);
    ASSERT_GTE(find_resolved_arr_confident(&out, "process", "Err"), 0);

    cbm_arena_destroy(&arena);
    PASS();
}

/* Cross-package receiver-method resolution when struct field type texts are
 * written through import aliases. parse_field_defs_into_type qualifies the
 * text with the defining module ("Svc:svc.Svc" in module test.main becomes
 * "test.main.svc.Svc") -- a QN that exists nowhere in the project-wide
 * registry, so the dispatch must re-qualify the alias segment through the
 * calling file's import map and land on the real receiver type. Covers a
 * concrete struct field and an interface-typed field. */
TEST(golsp_crossfile_aliased_field_requal) {
    const char *source = "package main\n\n"
                         "func callSvc(h *Handler) error {\n"
                         "\th.Svc.Ping()\n\treturn nil\n}\n\n"
                         "func callPb(h *Holder) error {\n"
                         "\th.C.Ping()\n\treturn nil\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "myapp/svc.Svc",
         .short_name = "Svc",
         .label = "Struct",
         .def_module_qn = "myapp/svc"},
        /* Receiver structs whose field texts use import aliases -- the trigger
         * for the wrong qualification. */
        {.qualified_name = "test.main.Handler",
         .short_name = "Handler",
         .label = "Struct",
         .def_module_qn = "test.main",
         .field_defs = "Svc:svc.Svc"},
        {.qualified_name = "test.main.Holder",
         .short_name = "Holder",
         .label = "Struct",
         .def_module_qn = "test.main",
         .field_defs = "C:pb.Client"},
        {.qualified_name = "myapp/pb.Client",
         .short_name = "Client",
         .label = "Interface",
         .def_module_qn = "myapp/pb",
         .method_names_str = "Ping",
         .is_interface = true},
        {.qualified_name = "myapp/svc.Svc.Ping",
         .short_name = "Ping",
         .label = "Method",
         .receiver_type = "myapp/svc.Svc",
         .def_module_qn = "myapp/svc",
         .return_types = "error"},
        {.qualified_name = "myapp/pb.Client.Ping",
         .short_name = "Ping",
         .label = "Method",
         .receiver_type = "myapp/pb.Client",
         .def_module_qn = "myapp/pb",
         .return_types = "error"},
    };
    for (auto &d : defs) {
        d.lang = CBM_LANG_GO;
    }
    const char *imp_names[] = {"svc", "pb"};
    const char *imp_qns[] = {"myapp/svc", "myapp/pb"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 6);
    ASSERT_NOT_NULL(reg);

    cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main", NULL, reg,
                                       imp_names, imp_qns, 2, NULL, &out);

    int svc_idx = find_resolved_arr_confident(&out, "callSvc", "Svc.Ping");
    if (svc_idx < 0) {
        for (int i = 0; i < out.count; i++) {
            const CBMResolvedCall *rc = &out.items[i];
            printf("    %s -> %s [%s %.2f]\n", rc->caller_qn ? rc->caller_qn : "(null)",
                   rc->callee_qn ? rc->callee_qn : "(null)", rc->strategy ? rc->strategy : "(null)",
                   rc->confidence);
        }
    }
    ASSERT_GTE(svc_idx, 0);
    ASSERT_STR_EQ(out.items[svc_idx].callee_qn, "myapp/svc.Svc.Ping");
    ASSERT_STR_EQ(out.items[svc_idx].strategy, "lsp_type_dispatch");
    ASSERT_TRUE(out.items[svc_idx].confidence >= 0.9f);

    int pb_idx = find_resolved_arr_confident(&out, "callPb", "Client.Ping");
    ASSERT_GTE(pb_idx, 0);
    ASSERT_STR_EQ(out.items[pb_idx].callee_qn, "myapp/pb.Client.Ping");
    ASSERT_TRUE(strcmp(out.items[pb_idx].strategy, "lsp_interface_dispatch") == 0 ||
                strcmp(out.items[pb_idx].strategy, "lsp_type_dispatch") == 0);
    ASSERT_TRUE(out.items[pb_idx].confidence >= 0.8f);

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_local_interface_single_impl) {
    const char *source =
        "package main\n\n"
        "import \"myapp/svc\"\n\n"
        "func process(s svc.Store) {\n\ts.Get(\"key\")\n\ts.Put(\"key\", \"val\")\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.process",
         .short_name = "process",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/svc.Store",
         .short_name = "Store",
         .label = "Interface",
         .def_module_qn = "myapp/svc",
         .method_names_str = "Get|Put",
         .is_interface = true},
        {.qualified_name = "myapp/svc.RedisStore",
         .short_name = "RedisStore",
         .label = "Class",
         .def_module_qn = "myapp/svc"},
        {.qualified_name = "myapp/svc.RedisStore.Get",
         .short_name = "Get",
         .label = "Method",
         .receiver_type = "myapp/svc.RedisStore",
         .def_module_qn = "myapp/svc"},
        {.qualified_name = "myapp/svc.RedisStore.Put",
         .short_name = "Put",
         .label = "Method",
         .receiver_type = "myapp/svc.RedisStore",
         .def_module_qn = "myapp/svc"},
    };
    const char *imp_names[] = {"svc"};
    const char *imp_qns[] = {"myapp/svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 5, imp_names,
                         imp_qns, 1, NULL, &out);

    int idxGet = find_resolved_arr_confident(&out, "process", "Get");
    ASSERT_GTE(idxGet, 0);
    ASSERT_STR_EQ(out.items[idxGet].strategy, "lsp_interface_resolve");
    ASSERT_STR_EQ(out.items[idxGet].callee_qn, "myapp/svc.RedisStore.Get");

    int idxPut = find_resolved_arr_confident(&out, "process", "Put");
    ASSERT_GTE(idxPut, 0);
    ASSERT_STR_EQ(out.items[idxPut].strategy, "lsp_interface_resolve");

    cbm_arena_destroy(&arena);
    PASS();
}

/* ── Suite ─────────────────────────────────────────────────────── */

/* ── Go init(): per-file caller QN (upstream #1910) ─────────────── */

/* Every init() of a package is its own node, pkg.init#<file>:<N>
 * (cbm_go_init_qn). The LSP's enclosing-function QN must be exactly that QN:
 * the pipeline joins LSP rows to textual calls by caller QN, so a flat
 * pkg.init loses every LSP resolution inside an init body. Two inits in one
 * file pin the ordinal; the method name exists on both types, so only the
 * typed receiver tells the targets apart. */
TEST(golsp_init_caller_qn_matches_def) {
    const char *source = "package main\n\n"
                         "type Codec struct{}\n\n"
                         "func (c *Codec) register() {}\n\n"
                         "type Store struct{}\n\n"
                         "func (s *Store) register() {}\n\n"
                         "func init() {\n\tc := &Codec{}\n\tc.register()\n}\n\n"
                         "func init() {\n\ts := &Store{}\n\ts.register()\n}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    const char *init1 = NULL;
    const char *init2 = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "init") == 0) {
            if (!init1) {
                init1 = d->qualified_name;
            } else {
                init2 = d->qualified_name;
            }
        }
    }
    ASSERT_NOT_NULL(init1);
    ASSERT_NOT_NULL(init2);
    ASSERT_NOT_NULL(strstr(init1, ".init#main.go:1"));
    ASSERT_NOT_NULL(strstr(init2, ".init#main.go:2"));

    int a = require_resolved(r, "init", "Codec.register");
    ASSERT_GTE(a, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[a].caller_qn, init1);
    int b = require_resolved(r, "init", "Store.register");
    ASSERT_GTE(b, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[b].caller_qn, init2);

    /* The join itself: each textual register() call finds its own init's row. */
    int joined = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (!c->callee_name || !strstr(c->callee_name, ".register")) {
            continue;
        }
        const CBMResolvedCall *rc = cbm_pipeline_find_lsp_resolution(&r->resolved_calls, c, false);
        ASSERT_NOT_NULL(rc);
        ASSERT_STR_EQ(rc->caller_qn, c->enclosing_func_qn);
        ASSERT_NOT_NULL(
            strstr(rc->callee_qn, strcmp(c->enclosing_func_qn, init1) == 0 ? "Codec" : "Store"));
        joined++;
    }
    ASSERT_EQ(joined, 2);
    cbm_free_result(r);
    PASS();
}

/* Cross-file twin: both cross entry points (per-file defs, and the shared
 * Tier-2 registry the pipeline uses) name the init caller from rel_path. */
TEST(golsp_crossfile_init_caller_qn_per_file) {
    const char *source = "package reg\n\n"
                         "func init() {\n\tc := NewCodec()\n\tc.Register()\n}\n\n"
                         "func init() {\n\ts := NewStore()\n\ts.Register()\n}\n";
    CBMLSPDef defs[6] = {};
    defs[0].qualified_name = "test.reg.NewCodec";
    defs[0].short_name = "NewCodec";
    defs[0].label = "Function";
    defs[0].def_module_qn = "test.reg";
    defs[0].return_types = "*Codec";
    defs[1].qualified_name = "test.reg.Codec";
    defs[1].short_name = "Codec";
    defs[1].label = "Class";
    defs[1].def_module_qn = "test.reg";
    defs[2].qualified_name = "test.reg.Codec.Register";
    defs[2].short_name = "Register";
    defs[2].label = "Method";
    defs[2].def_module_qn = "test.reg";
    defs[2].receiver_type = "test.reg.Codec";
    defs[3].qualified_name = "test.reg.NewStore";
    defs[3].short_name = "NewStore";
    defs[3].label = "Function";
    defs[3].def_module_qn = "test.reg";
    defs[3].return_types = "*Store";
    defs[4].qualified_name = "test.reg.Store";
    defs[4].short_name = "Store";
    defs[4].label = "Class";
    defs[4].def_module_qn = "test.reg";
    defs[5].qualified_name = "test.reg.Store.Register";
    defs[5].short_name = "Register";
    defs[5].label = "Method";
    defs[5].def_module_qn = "test.reg";
    defs[5].receiver_type = "test.reg.Store";

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.reg", "reg/b.go", defs, 6, NULL,
                         NULL, 0, NULL, &out);
    int c1 = find_resolved_arr_confident(&out, "init", "Codec.Register");
    ASSERT_GTE(c1, 0);
    ASSERT_STR_EQ(out.items[c1].caller_qn, "test.reg.init#b.go:1");
    int s1 = find_resolved_arr_confident(&out, "init", "Store.Register");
    ASSERT_GTE(s1, 0);
    ASSERT_STR_EQ(out.items[s1].caller_qn, "test.reg.init#b.go:2");

    CBMResolvedCallArray shared_out = {0};
    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 6);
    ASSERT_NOT_NULL(reg);
    cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.reg", "reg/b.go",
                                       reg, NULL, NULL, 0, NULL, &shared_out);
    int c2 = find_resolved_arr_confident(&shared_out, "init", "Codec.Register");
    ASSERT_GTE(c2, 0);
    ASSERT_STR_EQ(shared_out.items[c2].caller_qn, "test.reg.init#b.go:1");
    int s2 = find_resolved_arr_confident(&shared_out, "init", "Store.Register");
    ASSERT_GTE(s2, 0);
    ASSERT_STR_EQ(shared_out.items[s2].caller_qn, "test.reg.init#b.go:2");
    cbm_arena_destroy(&arena);
    PASS();
}

/* Upstream #2033 (4b03f7af): an identity alias declared in another file of
 * the same package. `type FeatureSet = bitmap` lives in one file,
 * `bitmap.Set` in a second, the call `reqs.Set` in a third, so only the defs
 * can carry the alias. A defined type (`type Defined bitmap`) must not
 * inherit bitmap's methods. The decoy `other.Set` keeps a name-only match from
 * passing. Both cross-file registries are checked. */
static void go_crossfile_alias_defs(CBMLSPDef *d) {
    d[0].qualified_name = "test.main.bitmap";
    d[0].short_name = "bitmap";
    d[0].label = "Class";
    d[0].def_module_qn = "test.main";
    d[1].qualified_name = "test.main.bitmap.Set";
    d[1].short_name = "Set";
    d[1].label = "Method";
    d[1].def_module_qn = "test.main";
    d[1].receiver_type = "test.main.bitmap";
    d[2].qualified_name = "test.main.FeatureSet";
    d[2].short_name = "FeatureSet";
    d[2].label = "Type";
    d[2].def_module_qn = "test.main";
    d[2].alias_target = "bitmap";
    d[3].qualified_name = "test.main.Defined";
    d[3].short_name = "Defined";
    d[3].label = "Class";
    d[3].def_module_qn = "test.main";
    d[4].qualified_name = "test.main.Framework";
    d[4].short_name = "Framework";
    d[4].label = "Struct";
    d[4].def_module_qn = "test.main";
    d[5].qualified_name = "test.main.Framework.NewFeatureSet";
    d[5].short_name = "NewFeatureSet";
    d[5].label = "Method";
    d[5].def_module_qn = "test.main";
    d[5].receiver_type = "test.main.Framework";
    d[5].return_types = "FeatureSet";
    d[6].qualified_name = "test.main.Framework.NewDefined";
    d[6].short_name = "NewDefined";
    d[6].label = "Method";
    d[6].def_module_qn = "test.main";
    d[6].receiver_type = "test.main.Framework";
    d[6].return_types = "Defined";
    d[7].qualified_name = "test.main.other";
    d[7].short_name = "other";
    d[7].label = "Struct";
    d[7].def_module_qn = "test.main";
    d[8].qualified_name = "test.main.other.Set";
    d[8].short_name = "Set";
    d[8].label = "Method";
    d[8].def_module_qn = "test.main";
    d[8].receiver_type = "test.main.other";
}

static const char *go_crossfile_alias_source = "package main\n\n"
                                               "func useAlias(f *Framework) {\n"
                                               "\treqs := f.NewFeatureSet()\n"
                                               "\treqs.Set(3)\n}\n\n"
                                               "func useDefined(f *Framework) {\n"
                                               "\td := f.NewDefined()\n"
                                               "\td.Set(3)\n}\n";

static int go_crossfile_alias_check(const CBMResolvedCallArray *out) {
    int idx = find_resolved_arr_confident(out, "useAlias", ".Set");
    if (idx < 0 || strcmp(out->items[idx].callee_qn, "test.main.bitmap.Set") != 0) {
        printf("  resolved calls (%d):\n", out->count);
        for (int i = 0; i < out->count; i++) {
            const CBMResolvedCall *rc = &out->items[i];
            printf("    %s -> %s [%s %.2f]\n", rc->caller_qn ? rc->caller_qn : "(null)",
                   rc->callee_qn ? rc->callee_qn : "(null)", rc->strategy ? rc->strategy : "(null)",
                   rc->confidence);
        }
    }
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out->items[idx].callee_qn, "test.main.bitmap.Set");
    /* Reached through alias_of: typed, not a name guess. */
    ASSERT_TRUE(strncmp(out->items[idx].strategy, "lsp_", 4) == 0);
    ASSERT_TRUE(strcmp(out->items[idx].strategy, "lsp_unresolved") != 0);
    ASSERT_TRUE(out->items[idx].confidence >= 0.9f);
    /* A defined type has its own (empty) method set. */
    ASSERT_EQ(find_resolved_arr_confident(out, "useDefined", "bitmap.Set"), -1);
    return 0;
}

TEST(golsp_crossfile_type_alias_method) {
    CBMLSPDef defs[9] = {};
    go_crossfile_alias_defs(defs);
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    cbm_run_go_lsp_cross(&arena, go_crossfile_alias_source, (int)strlen(go_crossfile_alias_source),
                         "test.main", NULL, defs, 9, NULL, NULL, 0, NULL, &out);
    int rc = go_crossfile_alias_check(&out);
    cbm_arena_destroy(&arena);
    if (rc != 0) {
        return rc;
    }
    PASS();
}

TEST(golsp_crossfile_type_alias_method_prebuilt) {
    CBMLSPDef defs[9] = {};
    go_crossfile_alias_defs(defs);
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 9);
    ASSERT_NOT_NULL(reg);
    cbm_run_go_lsp_cross_with_registry(&arena, go_crossfile_alias_source,
                                       (int)strlen(go_crossfile_alias_source), "test.main", NULL,
                                       reg, NULL, NULL, 0, NULL, &out);
    int rc = go_crossfile_alias_check(&out);
    cbm_arena_destroy(&arena);
    if (rc != 0) {
        return rc;
    }
    PASS();
}

/* ── Cross-file registrars: both routes (upstream bdc27776 and later) ── */

/* One Go CBMLSPDef; every string borrowed. */
static CBMLSPDef go_def(const char *qn, const char *short_name, const char *label,
                        const char *module_qn) {
    CBMLSPDef d = {};
    d.qualified_name = qn;
    d.short_name = short_name;
    d.label = label;
    d.def_module_qn = module_qn;
    d.lang = CBM_LANG_GO;
    return d;
}

/* Resolve `source` (module `module_qn`) against `defs` with the per-file
 * registrar (shared=false) or the shared Tier-2 one; the number of resolved
 * calls to exactly `callee`. */
static int go_cross_hits(bool shared, const char *source, const char *module_qn, CBMLSPDef *defs,
                         int def_count, const char **imp_names, const char **imp_qns, int imp_count,
                         const char *callee) {
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    if (shared) {
        CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, def_count);
        if (reg) {
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), module_qn, NULL,
                                               reg, imp_names, imp_qns, imp_count, NULL, &out);
        }
    } else {
        cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), module_qn, NULL, defs, def_count,
                             imp_names, imp_qns, imp_count, NULL, &out);
    }
    int hits = 0;
    for (int i = 0; i < out.count; i++) {
        if (out.items[i].callee_qn && strcmp(out.items[i].callee_qn, callee) == 0 &&
            out.items[i].confidence > 0.0f) {
            hits++;
        }
    }
    cbm_arena_destroy(&arena);
    return hits;
}

/* A method of Configuration registered before the struct makes a receiver
 * placeholder first; after finalize a type lookup answers with the last
 * entry of that name, so the struct's fields must sit on its own entry
 * (helm's `cfg.Releases.Get`, upstream bdc27776). */
static int go_registry_field_case(bool shared) {
    const char *source = "package main\n\n"
                         "import \"p/cfg\"\n\n"
                         "func run(c *cfg.Configuration) string {\n"
                         "\treturn c.Releases.Get(\"x\")\n}\n";
    CBMLSPDef defs[5] = {go_def("test.main.run", "run", "Function", "test.main"),
                         go_def("p.cfg.Configuration.hook", "hook", "Method", "p.cfg"),
                         go_def("p.cfg.Configuration", "Configuration", "Struct", "p.cfg"),
                         go_def("p.cfg.Storage", "Storage", "Struct", "p.cfg"),
                         go_def("p.cfg.Storage.Get", "Get", "Method", "p.cfg")};
    defs[1].receiver_type = "p.cfg.Configuration";
    defs[2].field_defs = "Releases:*Storage";
    defs[4].receiver_type = "p.cfg.Storage";
    defs[4].return_types = "string";
    const char *imp_names[] = {"cfg"};
    const char *imp_qns[] = {"p.cfg"};
    int hits = go_cross_hits(shared, source, "test.main", defs, 5, imp_names, imp_qns, 1,
                             "p.cfg.Storage.Get");
    printf("  go registry (%s): run -> Storage.Get resolved %d\n", shared ? "shared" : "per-file",
           hits);
    ASSERT_EQ(hits, 1);
    PASS();
}

TEST(golsp_cross_fields_survive_an_earlier_receiver_per_file) {
    return go_registry_field_case(false);
}

TEST(golsp_cross_fields_survive_an_earlier_receiver_shared) {
    return go_registry_field_case(true);
}

/* A field text `store.Storage` written in package cfg reaches the registry as
 * "p.cfg.store.Storage"; a file importing both cfg and store requalifies it
 * through the LAST alias segment (store's), never cfg's own segment, whatever
 * the import order (fork-side, found porting upstream bdc27776). */
static int go_requalify_case(bool shared) {
    const char *source = "package main\n\n"
                         "import (\n\t\"p/cfg\"\n\t\"p/store\"\n)\n\n"
                         "func run(c *cfg.Configuration) string {\n"
                         "\treturn c.Releases.Get(\"x\")\n}\n\n"
                         "func keep(s *store.Storage) string { return s.Get(\"y\") }\n";
    CBMLSPDef defs[4] = {go_def("p.cfg.Configuration.hook", "hook", "Method", "p.cfg"),
                         go_def("p.cfg.Configuration", "Configuration", "Struct", "p.cfg"),
                         go_def("p.store.Storage", "Storage", "Struct", "p.store"),
                         go_def("p.store.Storage.Get", "Get", "Method", "p.store")};
    defs[0].receiver_type = "p.cfg.Configuration";
    defs[1].field_defs = "Releases:*store.Storage";
    defs[3].receiver_type = "p.store.Storage";
    defs[3].return_types = "string";
    const char *imp_names[] = {"cfg", "store"};
    const char *imp_qns[] = {"p.cfg", "p.store"};
    int hits = go_cross_hits(shared, source, "test.main", defs, 4, imp_names, imp_qns, 2,
                             "p.store.Storage.Get");
    printf("  go requalify (%s): Storage.Get resolved %d (run + keep)\n",
           shared ? "shared" : "per-file", hits);
    ASSERT_EQ(hits, 2);
    PASS();
}

TEST(golsp_cross_field_text_requalified_by_last_alias_per_file) {
    return go_requalify_case(false);
}

TEST(golsp_cross_field_text_requalified_by_last_alias_shared) {
    return go_requalify_case(true);
}

/* `package svc` and `package svc_test` in one directory both declare a struct
 * S (one QN): which S a lookup answers with depends on file order, so a field
 * they declare differently is registered for neither, and the answer is the
 * same in both orders. Build variants that agree keep their fields. */
static int go_shared_qn_case(bool shared) {
    const char *source = "package svc_test\n\n"
                         "func run(s *S) string { return s.X.Get() }\n";
    CBMLSPDef real_s = go_def("p.svc.S", "S", "Struct", "p.svc");
    real_s.field_defs = "X:*Real";
    CBMLSPDef fake_s = real_s;
    fake_s.field_defs = "X:*Fake";
    CBMLSPDef rest[4] = {go_def("p.svc.Real", "Real", "Struct", "p.svc"),
                         go_def("p.svc.Real.Get", "Get", "Method", "p.svc"),
                         go_def("p.svc.Fake", "Fake", "Struct", "p.svc"),
                         go_def("p.svc.Fake.Get", "Get", "Method", "p.svc")};
    rest[1].receiver_type = "p.svc.Real";
    rest[1].return_types = "string";
    rest[3].receiver_type = "p.svc.Fake";
    rest[3].return_types = "string";
    int hits[2][2];
    for (int order = 0; order < 2; order++) {
        CBMLSPDef defs[6] = {order ? fake_s : real_s, order ? real_s : fake_s};
        memcpy(defs + 2, rest, sizeof(rest));
        hits[order][0] =
            go_cross_hits(shared, source, "p.svc", defs, 6, NULL, NULL, 0, "p.svc.Real.Get");
        hits[order][1] =
            go_cross_hits(shared, source, "p.svc", defs, 6, NULL, NULL, 0, "p.svc.Fake.Get");
    }
    printf("  go shared QN (%s): order A real=%d fake=%d, order B real=%d fake=%d\n",
           shared ? "shared" : "per-file", hits[0][0], hits[0][1], hits[1][0], hits[1][1]);
    ASSERT_EQ(hits[0][0] + hits[0][1] + hits[1][0] + hits[1][1], 0);
    /* Build variants of one struct: the same fields give one answer in every
     * order, so the fields stay. */
    CBMLSPDef variants[6] = {real_s, real_s};
    memcpy(variants + 2, rest, sizeof(rest));
    int same = go_cross_hits(shared, source, "p.svc", variants, 6, NULL, NULL, 0, "p.svc.Real.Get");
    /* Variants that differ elsewhere (prometheus' labels.Builder: one adds
     * fields) keep the field they declare alike, in both orders. */
    CBMLSPDef wider = real_s;
    wider.field_defs = "X:*Real|Extra:int";
    int partial[2];
    for (int order = 0; order < 2; order++) {
        CBMLSPDef defs[6] = {order ? wider : real_s, order ? real_s : wider};
        memcpy(defs + 2, rest, sizeof(rest));
        partial[order] =
            go_cross_hits(shared, source, "p.svc", defs, 6, NULL, NULL, 0, "p.svc.Real.Get");
    }
    printf("  go shared QN (%s): same fields real=%d, agreed field %d/%d\n",
           shared ? "shared" : "per-file", same, partial[0], partial[1]);
    ASSERT_EQ(same, 1);
    ASSERT_EQ(partial[0], 1);
    ASSERT_EQ(partial[1], 1);
    PASS();
}

TEST(golsp_cross_shared_type_qn_keeps_only_agreed_fields_per_file) {
    return go_shared_qn_case(false);
}

TEST(golsp_cross_shared_type_qn_keeps_only_agreed_fields_shared) {
    return go_shared_qn_case(true);
}

/* A closure parameter is typed wherever the literal stands, here as a
 * composite literal's field value (a test table), not only where the literal
 * is evaluated (upstream dfa84677). */
TEST(golsp_closure_param_in_composite_literal) {
    const char *source = "package main\n\n"
                         "type Store struct{ n int }\n\n"
                         "func (s *Store) Get(k string) string { return k }\n\n"
                         "type stub struct {\n\trun func(s *Store) string\n}\n\n"
                         "func Closure() string {\n"
                         "\ttt := []stub{{run: func(s *Store) string { return s.Get(\"x\") }}}\n"
                         "\treturn tt[0].run(nil)\n}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "Closure", "Store.Get");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0.0f);
    cbm_free_result(r);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
/* A struct's embedded-type text is built once, with one buffer: the
 * extractor's work for n embedded types is linear in n (upstream 05ef90bf). */
static uint64_t go_embedded_work(int n) {
    size_t cap = (size_t)n * 24 + 256;
    char *src = (char *)calloc(cap, 1);
    if (!src) {
        return 0;
    }
    size_t at = (size_t)snprintf(
        src, cap, "package p\n\nimport \"example.com/demo/parts\"\n\ntype S struct {\n");
    for (int i = 0; i < n; i++) {
        at += (size_t)snprintf(src + at, cap - at, "\tparts.E%d\n", i);
    }
    at += (size_t)snprintf(src + at, cap - at, "}\n");
    uint64_t before = cbm_extract_test_go_embedded_work();
    CBMFileResult *r = cbm_extract_file(src, (int)at, CBM_LANG_GO, "proj", "p/s.go", 0, NULL, NULL);
    uint64_t work = cbm_extract_test_go_embedded_work() - before;
    /* the whole list is there: n spellings, the last one included */
    char last[32];
    snprintf(last, sizeof(last), "parts.E%d", n - 1);
    bool whole = false;
    for (int i = 0; r && i < r->defs.count; i++) {
        const char *e = r->defs.items[i].go_embedded;
        whole = whole || (e && strstr(e, last));
    }
    cbm_free_result(r);
    free(src);
    return whole ? work : 0;
}

static bool go_work_linear(uint64_t small, uint64_t large) {
    /* Twice the input: close to twice the work (names grow by a digit). */
    return small > 0 && large * 10 >= small * 18 && large * 10 <= small * 23;
}

TEST(golsp_embedded_text_work_grows_linearly) {
    uint64_t small = go_embedded_work(2000);
    uint64_t mid = go_embedded_work(4000);
    uint64_t large = go_embedded_work(8000);
    printf("  go embedded text work: 2000 embeds=%llu 4000=%llu 8000=%llu\n",
           (unsigned long long)small, (unsigned long long)mid, (unsigned long long)large);
    ASSERT_TRUE(go_work_linear(small, mid));
    ASSERT_TRUE(go_work_linear(mid, large));
    PASS();
}
#endif

/* The extractor records a struct's embedded types as written, in order; a
 * struct without any and every other language record none. */
TEST(golsp_extract_go_embedded_text) {
    const char *source = "package p\n\nimport \"example.com/demo/base\"\n\n"
                         "type S struct {\n\tbase.Base\n\t*Local\n\tname string\n"
                         "\tGen[int]\n}\n\ntype Plain struct{ n int }\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    const char *s_emb = NULL;
    bool plain_seen = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "S") == 0)
            s_emb = d->go_embedded;
        if (d->name && strcmp(d->name, "Plain") == 0) {
            plain_seen = true;
            ASSERT_NULL(d->go_embedded);
        }
    }
    ASSERT_TRUE(plain_seen);
    ASSERT_NOT_NULL(s_emb);
    /* tree-sitter's embedded pointer field keeps `*` outside its type node */
    ASSERT_STR_EQ(s_emb, "base.Base|Local|Gen[int]");
    cbm_free_result(r);
    PASS();
}

/* Promotion on both registrar routes, from a struct of another file whose
 * embedded spellings come with the declaring file's identities: `base.Base`
 * resolves through its identity, `*Local` to the declaring package. The
 * walked file imports neither. A spelling without identity (`sync.Mutex`)
 * promotes nothing but is a field named Mutex. */
static int go_promotion_case(bool shared) {
    const char *source = "package main\n\n"
                         "import \"p/outer\"\n\n"
                         "func run(o *outer.Outer) string { return o.Hello() + o.Bye() }\n\n"
                         "func lock(o *outer.Outer) { o.Mutex.Lock() }\n";
    CBMLSPDef defs[6] = {go_def("p.outer.Outer", "Outer", "Struct", "p.outer"),
                         go_def("p.outer.Local", "Local", "Struct", "p.outer"),
                         go_def("p.outer.Local.Bye", "Bye", "Method", "p.outer"),
                         go_def("p.base.Base", "Base", "Struct", "p.base"),
                         go_def("p.base.Base.Hello", "Hello", "Method", "p.base"),
                         go_def("p.base.Base.Lock", "Lock", "Method", "p.base")};
    defs[0].embedded_types = "base.Base|*Local|sync.Mutex";
    defs[0].go_type_identities = "base.Base=p.base.Base";
    defs[3].field_defs = "Mutex:*Base";
    defs[2].receiver_type = "p.outer.Local";
    defs[4].receiver_type = "p.base.Base";
    defs[5].receiver_type = "p.base.Base";
    const char *imp_names[] = {"outer"};
    const char *imp_qns[] = {"p.outer"};
    int hello = go_cross_hits(shared, source, "test.main", defs, 6, imp_names, imp_qns, 1,
                              "p.base.Base.Hello");
    int bye = go_cross_hits(shared, source, "test.main", defs, 6, imp_names, imp_qns, 1,
                            "p.outer.Local.Bye");
    int lock = go_cross_hits(shared, source, "test.main", defs, 6, imp_names, imp_qns, 1,
                             "p.base.Base.Lock");
    printf("  go promotion (%s): Hello=%d Bye=%d Mutex.Lock=%d\n", shared ? "shared" : "per-file",
           hello, bye, lock);
    ASSERT_EQ(hello, 1);
    ASSERT_EQ(bye, 1);
    ASSERT_EQ(lock, 0); /* o.Mutex is the embedded sync.Mutex, not Base's field */
    PASS();
}

TEST(golsp_cross_embedded_promotion_per_file) {
    return go_promotion_case(false);
}

TEST(golsp_cross_embedded_promotion_shared) {
    return go_promotion_case(true);
}

SUITE(go_lsp) {
    /* Single-file: param type inference */
    RUN_TEST(golsp_param_type_simple);
    RUN_TEST(golsp_param_type_multi);

    /* Return type propagation */
    RUN_TEST(golsp_return_type);
    RUN_TEST(golsp_return_type_chain);

    /* Method chaining */
    RUN_TEST(golsp_method_chaining);

    /* Multi-return */
    RUN_TEST(golsp_multi_return);

    /* Channel receive */
    RUN_TEST(golsp_channel_receive);

    /* Range variables */
    RUN_TEST(golsp_range_slice);
    RUN_TEST(golsp_range_map);

    /* Type switch */
    RUN_TEST(golsp_type_switch);

    /* Closures */
    RUN_TEST(golsp_closure);

    /* Composite literals */
    RUN_TEST(golsp_composite_literal);
    RUN_TEST(golsp_composite_literal_direct);

    /* Builtins */
    RUN_TEST(golsp_make_slice);

    /* Type assertions */
    RUN_TEST(golsp_type_assertion);

    /* Struct embedding */
    RUN_TEST(golsp_struct_embedding);

    /* Interface dispatch */
    RUN_TEST(golsp_interface_dispatch);

    /* Generics */
    RUN_TEST(golsp_explicit_generics);
    RUN_TEST(golsp_implicit_generics);

    /* Return types + param names */
    RUN_TEST(golsp_return_types_extracted);
    RUN_TEST(golsp_param_names_extracted);

    /* Direct calls */
    RUN_TEST(golsp_direct_func_call);

    /* Stdlib */
    RUN_TEST(golsp_stdlib_os_open);
    RUN_TEST(golsp_stdlib_fmt_sprintf);

    /* Golden regression (WS9) */
    RUN_TEST(golsp_golden_method_on_value);
    RUN_TEST(golsp_golden_fmt_println);
    RUN_TEST(golsp_golden_same_file_func);

    /* Select receive */
    RUN_TEST(golsp_select_receive);

    /* Struct field access */
    RUN_TEST(golsp_struct_field_access);

    /* Pointer/value receivers */
    RUN_TEST(golsp_pointer_value_receivers);

    /* Diagnostics */
    RUN_TEST(golsp_diagnostics);

    /* Variadic */
    RUN_TEST(golsp_variadic_args);

    /* Named returns */
    RUN_TEST(golsp_named_returns);

    /* Type alias */
    RUN_TEST(golsp_type_alias);

    /* Interface satisfaction */
    RUN_TEST(golsp_interface_satisfaction);

    /* Package-level vars */
    RUN_TEST(golsp_package_level_var);
    RUN_TEST(golsp_package_level_const);

    /* If-init, for-init, switch-init */
    RUN_TEST(golsp_if_init);
    RUN_TEST(golsp_embedded_field_promotion);
    RUN_TEST(golsp_for_init);
    RUN_TEST(golsp_type_conversion);
    RUN_TEST(golsp_multi_name_var);
    RUN_TEST(golsp_switch_init);

    /* Interface method dispatch variants */
    RUN_TEST(golsp_interface_method_single_file);
    RUN_TEST(golsp_interface_method_field_chain);

    /* Cross-file */
    RUN_TEST(golsp_crossfile_method_dispatch);
    RUN_TEST(golsp_crossfile_return_type_chain);
    RUN_TEST(golsp_crossfile_interface_dispatch);
    RUN_TEST(golsp_crossfile_interface_field_chain);
    RUN_TEST(golsp_crossfile_aliased_field_requal);
    RUN_TEST(golsp_crossfile_map_index);
    RUN_TEST(golsp_crossfile_stdlib_interface);
    RUN_TEST(golsp_crossfile_local_interface_single_impl);
    RUN_TEST(golsp_init_caller_qn_matches_def);
    RUN_TEST(golsp_crossfile_init_caller_qn_per_file);
    RUN_TEST(golsp_crossfile_type_alias_method);
    RUN_TEST(golsp_crossfile_type_alias_method_prebuilt);
    RUN_TEST(golsp_cross_fields_survive_an_earlier_receiver_per_file);
    RUN_TEST(golsp_cross_fields_survive_an_earlier_receiver_shared);
    RUN_TEST(golsp_cross_field_text_requalified_by_last_alias_per_file);
    RUN_TEST(golsp_cross_field_text_requalified_by_last_alias_shared);
    RUN_TEST(golsp_cross_shared_type_qn_keeps_only_agreed_fields_per_file);
    RUN_TEST(golsp_cross_shared_type_qn_keeps_only_agreed_fields_shared);
    RUN_TEST(golsp_closure_param_in_composite_literal);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(golsp_embedded_text_work_grows_linearly);
#endif
    RUN_TEST(golsp_extract_go_embedded_text);
    RUN_TEST(golsp_cross_embedded_promotion_per_file);
    RUN_TEST(golsp_cross_embedded_promotion_shared);
}
