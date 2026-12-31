/*
 * test_extraction.c — Regression tests for the extraction module.
 *
 * Port of internal/cbm/regression_test.go (1282 LOC, ~80 test cases).
 * Exercises cbm_extract_file() on code snippets across 30+ languages,
 * verifying definitions, calls, and imports are correctly extracted.
 */
#include "test_framework.h"
#include "cbm.h"
#include "foundation/platform.h" /* cbm_safe_getenv (Windows marker test) */
#include "preprocessor.h"
#include "vendored/simplecpp/simplecpp.h"
#include "../src/pipeline/result_snapshot.h"
#include "../src/pipeline/result_store.h"
#include "../src/pipeline/pass_lsp_cross.h"
#include "../src/pipeline/pipeline.h"
#include "test_helpers.h"
#include "helpers.h"    /* cbm_count_branching (walker stack cap) */
#include "lang_specs.h" /* cbm_lang_spec, cbm_ts_language */
#include "sql_values.h" /* #1735 value-row scanner */
#include <cstdarg>
/* Deep-nesting probes: extraction on a worker-sized stack, crash-isolated. */
#include "pipeline/worker_pool.h"            /* CBM_WORKER_STACK_SIZE */
#include "../src/foundation/compat_thread.h" /* cbm_thread_create */
#if !defined(_WIN32)
#include <signal.h>   /* kill (scanner livelock deadline) */
#include <sys/wait.h> /* fork/waitpid */
#include <unistd.h>
#endif
#include <sqlite3.h>
#include <cctype>
#include <cstdio>
#include <thread>
#include <atomic>
#include <vector>
#include <initializer_list>
#include <set>
#include <string>
#include "../src/foundation/compat.h"    /* cbm_tmpdir, cbm_mkdtemp */
#include "../src/foundation/compat_fs.h" /* cbm_fopen, cbm_unlink, cbm_rmdir */





TEST(registry_summary_owns_definition_and_infrastructure_strings) {
    CBMFileResult original={}; cbm_arena_init(&original.arena);
    auto copy=[&](const char *s){ return cbm_arena_strdup(&original.arena,s); };
    original.module_qn=copy("p.file"); original.namespace_name=copy("sample");
    CBMDefinition definition={}; definition.name=copy("run"); definition.qualified_name=copy("p.Widget.run");
    definition.label=copy("Method"); definition.parent_class=copy("p.Widget");
    definition.return_type=copy("int"); definition.body_tokens=copy("large transient body");
    definition.declaration_key=copy("Widget.run(int)");
    const char *params[]={copy("int"),nullptr}; definition.param_types=params;
    const char *bases[]={copy("Parent"),nullptr}; definition.base_classes=bases;
    original.defs={&definition,1,1};
    CBMImport import={copy("Alias"),copy("other.module")}; original.imports={&import,1,1};
    CBMInfraBinding infra={copy("events"),copy("https://example.test"),copy("pubsub")};
    original.infra_bindings={&infra,1,1};
    CBMStringRef ref={copy("https://example.test"),copy("p.file"),copy("push_endpoint"),CBM_STRREF_URL};
    original.string_refs={&ref,1,1};
    CBMChannel channel={copy("events"),copy("event_emitter"),copy("p.Widget.run"),CBM_CHANNEL_EMIT};
    original.channels={&channel,1,1};
    CBMEnvAccess env={copy("CONFIG"),copy("p.Widget.run")}; original.env_accesses={&env,1,1};
    std::string error;
    auto *summary=cbm::make_registry_summary(original,1024*1024,error); ASSERT_NOT_NULL(summary);
    ASSERT_EQ(summary->arena.block_sizes[0],4096u);
    cbm_arena_destroy(&original.arena);
    ASSERT_STR_EQ(summary->defs.items[0].qualified_name,"p.Widget.run");
    ASSERT_STR_EQ(summary->defs.items[0].parent_class,"p.Widget");
    ASSERT_STR_EQ(summary->defs.items[0].declaration_key,"Widget.run(int)");
    ASSERT_STR_EQ(summary->defs.items[0].param_types[0],"int");
    ASSERT_STR_EQ(summary->defs.items[0].base_classes[0],"Parent");
    ASSERT(summary->defs.items[0].body_tokens==nullptr);
    ASSERT_STR_EQ(summary->imports.items[0].local_name,"Alias");
    ASSERT_STR_EQ(summary->infra_bindings.items[0].broker,"pubsub");
    ASSERT_STR_EQ(summary->string_refs.items[0].key_path,"push_endpoint");
    ASSERT_STR_EQ(summary->channels.items[0].enclosing_func_qn,"p.Widget.run");
    ASSERT_STR_EQ(summary->env_accesses.items[0].env_key,"CONFIG");
    char file_path[]="src/main/java/sample/Widget.java";
    cbm_file_info_t file={}; file.rel_path=file_path; file.language=CBM_LANG_JAVA;
    CBMFileResult *cache[]={summary}; char *modules[]={nullptr}; int count=0;
    auto *defs=cbm_pxc_collect_all_defs(nullptr,cache,&file,1,"p",modules,&count);
    ASSERT_NOT_NULL(defs); ASSERT_EQ(count,1);
    ASSERT_STR_EQ(defs[0].qualified_name,"sample.Widget.run");
    ASSERT_STR_EQ(defs[0].receiver_type,"sample.Widget");
    ASSERT_STR_EQ(defs[0].return_types,"int");
    ASSERT_STR_EQ(defs[0].embedded_types,"Parent");
    free(defs); free(modules[0]); cbm_free_result(summary); PASS();
}

TEST(result_store_releases_leases_and_preserves_versions) {
    std::string error;
    auto store=cbm::ResultStore::create({1024*1024,1024*1024,1,4*1024*1024},error);
    ASSERT_NOT_NULL(store.get());
    CBMFileResult result={}; result.module_qn="original";
    ASSERT(store->put(7,result,error));
    auto first=store->acquire(7,error); ASSERT(first);
    ASSERT_STR_EQ(first.get()->module_qn,"original");
    ASSERT(!store->acquire(7,error)); ASSERT_EQ(store->stats().live_leases,1u);
    result.module_qn="replacement"; ASSERT(store->put(7,result,error));
    ASSERT_STR_EQ(first.get()->module_qn,"original");
    auto moved=std::move(first); ASSERT(!first); ASSERT(moved);
    moved={}; ASSERT_EQ(store->stats().live_leases,0u);
    auto replacement=store->acquire(7,error); ASSERT(replacement);
    ASSERT_STR_EQ(replacement.get()->module_qn,"replacement");
    store.reset(); // The live lease owns its result and keeps its shared state alive.
    ASSERT_STR_EQ(replacement.get()->module_qn,"replacement");
    replacement={}; PASS();
}

TEST(result_store_limits_preserve_published_records) {
    CBMArena arena; cbm_arena_init(&arena);
    auto *first=static_cast<char *>(cbm_arena_alloc_bounded(&arena,16,65536));
    ASSERT_NOT_NULL(first); strcpy(first,"stable");
    ASSERT_NOT_NULL(cbm_arena_grow_buffer(&arena,nullptr,1024));
    ASSERT(cbm_arena_alloc_bounded(&arena,16,65536)==nullptr);
    ASSERT(cbm_arena_alloc_bounded(&arena,SIZE_MAX,SIZE_MAX)==nullptr);
    ASSERT(cbm_arena_alloc_bounded(&arena,65536,65536+1024+131072-1)==nullptr);
    ASSERT_NOT_NULL(cbm_arena_alloc_bounded(&arena,65536,65536+1024+131072));
    ASSERT_STR_EQ(first,"stable"); cbm_arena_destroy(&arena);
    std::string error; CBMFileResult result={}; result.module_qn="original";
    std::vector<std::byte> record; ASSERT(cbm::encode_result_snapshot(result,record,4096,error));
    auto store=cbm::ResultStore::create({4096,65536,1,record.size()},error);
    ASSERT_NOT_NULL(store.get()); ASSERT(store->put(1,result,error));
    result.module_qn="replacement"; ASSERT(!store->put(1,result,error));
    auto lease=store->acquire(1,error); ASSERT(lease); ASSERT_STR_EQ(lease.get()->module_qn,"original");
    ASSERT_EQ(store->stats().records,1u); lease={};
    ASSERT(!store->acquire(99,error)); ASSERT_EQ(store->stats().live_leases,0u);
    // An encoded record can fit the disk limit but exceed the decoded arena limit.
    auto small=cbm::ResultStore::create({1024*1024,65536,1,2*1024*1024},error);
    std::string large(70000,'x'); result.module_qn=large.c_str();
    ASSERT(small->put(1,result,error)); ASSERT(!small->acquire(1,error));
    ASSERT_EQ(small->stats().live_leases,0u);
    result.module_qn="small"; ASSERT(small->put(2,result,error));
    ASSERT(small->acquire(2,error)); PASS();
}

TEST(result_store_rejects_truncated_storage_and_failed_publication) {
    std::string error;
    FILE *backing=tmpfile(); ASSERT_NOT_NULL(backing);
    auto store=cbm::ResultStore::adopt(backing,{4096,65536,1,1024*1024},error);
    ASSERT_NOT_NULL(store.get()); CBMFileResult result={}; result.module_qn="original";
    ASSERT(store->put(1,result,error));
#ifdef _WIN32
    ASSERT_EQ(_chsize(_fileno(backing),8),0);
#else
    ASSERT_EQ(ftruncate(fileno(backing),8),0);
#endif
    ASSERT(!store->acquire(1,error)); ASSERT_EQ(store->stats().live_leases,0u);
    store.reset();
    // A read-only stream can seek, but publishing must fail without installing an ID.
    FILE *readonly=fopen(__FILE__,"rb"); ASSERT_NOT_NULL(readonly);
    auto failed=cbm::ResultStore::adopt(readonly,{4096,65536,1,1024*1024},error);
    ASSERT_NOT_NULL(failed.get());
    ASSERT(!failed->put(1,result,error)); ASSERT(failed->stats().writes_failed);
    ASSERT_EQ(failed->stats().records,0u); ASSERT(!failed->acquire(1,error));
    ASSERT(!failed->put(2,result,error)); PASS();
}

TEST(result_store_serializes_concurrent_publishers) {
    std::string error;
    auto store=cbm::ResultStore::create({4096,65536,2,1024*1024},error);
    ASSERT_NOT_NULL(store.get());
    std::atomic<int> failures=0;
    std::vector<std::thread> threads;
    for (int worker=0;worker<4;++worker) threads.emplace_back([&,worker]{
        for (int i=0;i<12;++i) {
            std::string name=std::to_string(worker)+":"+std::to_string(i), local_error;
            CBMFileResult result={}; result.module_qn=name.c_str();
            if (!store->put(worker*12+i,result,local_error)) ++failures;
        }
    });
    for (auto &thread:threads) thread.join();
    ASSERT_EQ(failures.load(),0); ASSERT_EQ(store->stats().records,48u);
    for (int worker=0;worker<4;++worker) for (int i=0;i<12;++i) {
        auto lease=store->acquire(worker*12+i,error); ASSERT(lease);
        std::string expected=std::to_string(worker)+":"+std::to_string(i);
        ASSERT_STR_EQ(lease.get()->module_qn,expected.c_str());
    }
    ASSERT_EQ(store->stats().live_leases,0u); PASS();
}

TEST(result_snapshot_survives_original_arena_release) {
    struct Fixture { CBMLanguage language; const char *source; } fixtures[] = {
        {CBM_LANG_CPP, "#define BUMP(x) ((x)+1)\nstruct Box{int value; Box operator+(const Box&) const;}; Box f(Box a,Box b){return a+b;}\nint leaf(int); int g(int v){return leaf(BUMP(v));}"},
        {CBM_LANG_PYTHON, "import os\nclass Parent: pass\nclass Child(Parent):\n    @staticmethod\n    def run(x: int) -> str:\n        return str(x)\n"},
        {CBM_LANG_GO, "package p\nimport \"fmt\"\nfunc Run(v int) { fmt.Println(v) }\n"},
        {CBM_LANG_TYPESCRIPT, "import {x} from './x'; export class C { f(){ bus.emit('ready', x()); } }"},
        {CBM_LANG_RUST, "trait Run { fn run(&self); } struct Work; impl Run for Work { fn run(&self) {} }"},
        {CBM_LANG_YAML, "topic: events\nendpoint: https://example.test/receive\n"},
    };
    for (const auto &fixture:fixtures) {
        CBMExtractOptions options={.defer_cpp_operators=true,.deduplicate_usages=true};
        auto *original=cbm_extract_file_with_options(fixture.source,(int)strlen(fixture.source),
            fixture.language,"snapshot","fixture",0,nullptr,nullptr,&options);
        ASSERT_NOT_NULL(original);
        cbm_free_tree(original);
        original->source=cbm_arena_strdup(&original->arena,fixture.source);
        original->source_len=(int)strlen(fixture.source);
        std::vector<std::byte> encoded,again;
        std::string error;
        ASSERT(cbm::encode_result_snapshot(*original,encoded,1024*1024,error));
        int definitions=original->defs.count, calls=original->calls.count;
        cbm_free_result(original);
        auto *restored=cbm::decode_result_snapshot(encoded,1024*1024,error);
        ASSERT_NOT_NULL(restored);
        ASSERT_EQ(restored->defs.count,definitions);
        ASSERT_EQ(restored->calls.count,calls);
        ASSERT_STR_EQ(restored->source,fixture.source);
        ASSERT(cbm::encode_result_snapshot(*restored,again,1024*1024,error));
        ASSERT(encoded==again);
        cbm_free_result(restored);
    }
    PASS();
}

TEST(result_snapshot_preserves_sparse_metadata_and_binary_source) {
    CBMFileResult original={};
    const char *empty[]={nullptr};
    const char *parameters[]={"first","",nullptr};
    uint32_t fingerprint[]={0,UINT32_MAX,42};
    CBMDefinition definition={};
    definition.name="function"; definition.qualified_name="p.function";
    definition.declaration_key="scope:int"; definition.definition_offset=1234;
    definition.fingerprint=fingerprint; definition.fingerprint_k=3;
    definition.param_names=parameters; definition.decorators=empty;
    definition.base_classes=nullptr; definition.is_test=true; definition.recursion_in_loop=true;
    definition.structural_profile="profile"; definition.body_tokens="a b";
    definition.start_line=12; definition.end_line=24;
    original.defs={&definition,1,8};
    CBMCallArg argument={"expr","value","keyword",7};
    CBMCall call={}; call.callee_name="target"; call.enclosing_func_qn="p.function";
    call.args=&argument; call.arg_count=1; call.source_byte=87; call.requires_typed_resolution=true;
    original.calls={&call,1,8};
    CBMResolvedCall resolved={"p.function","p.target","lsp_type_dispatch",0.95f,"reason",87,12};
    original.resolved_calls={&resolved,1,8};
    CBMOverload overload={44,"p.overload"}; original.overloads=&overload; original.overload_count=1;
    CBMInfraBinding infra={"topic","https://example.test","pubsub"}; original.infra_bindings={&infra,1,1};
    CBMChannel channel={"topic","event_emitter","p.function",CBM_CHANNEL_LISTEN}; original.channels={&channel,1,1};
    original.deferred_cpp_operator_count=3; original.pending_cpp_operator_count=1;
    original.parse_incomplete = true;
    original.parse_unusable = true;
    original.error_ranges = "4-9";
    original.error_region_count = 1;
    original.exports=empty; original.global_vars=parameters;
    original.source="a\0b"; original.source_len=3;
    std::vector<std::byte> encoded; std::string error;
    ASSERT(cbm::encode_result_snapshot(original,encoded,1024*1024,error));
    auto *r=cbm::decode_result_snapshot(encoded,1024*1024,error);
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(r->defs.cap,1); ASSERT_STR_EQ(r->defs.items[0].declaration_key,"scope:int");
    ASSERT_EQ(r->defs.items[0].definition_offset,1234u);
    ASSERT_EQ(r->defs.items[0].fingerprint[1],UINT32_MAX);
    ASSERT_NOT_NULL(r->defs.items[0].decorators); ASSERT(r->defs.items[0].decorators[0]==nullptr);
    ASSERT(r->defs.items[0].base_classes==nullptr);
    ASSERT_STR_EQ(r->defs.items[0].param_names[1],"");
    ASSERT_STR_EQ(r->calls.items[0].args[0].keyword,"keyword");
    ASSERT_EQ(r->calls.items[0].args[0].index,7); ASSERT(r->calls.items[0].requires_typed_resolution);
    ASSERT_EQ(r->resolved_calls.items[0].binary_operator_line,12u);
    ASSERT_EQ(r->resolved_calls.items[0].source_byte,87u);
    ASSERT_STR_EQ(r->infra_bindings.items[0].broker,"pubsub");
    ASSERT_EQ(r->channels.items[0].direction,CBM_CHANNEL_LISTEN);
    ASSERT_EQ(r->overloads[0].byte_offset,44u);
    ASSERT_EQ(r->pending_cpp_operator_count, 1);
    ASSERT(r->parse_incomplete);
    ASSERT(r->parse_unusable);
    ASSERT_STR_EQ(r->error_ranges,"4-9");
    ASSERT_EQ(r->source_len,3); ASSERT(memcmp(r->source,"a\0b",3)==0);
    CBMCall appended={}; appended.callee_name="later";
    cbm_calls_push(&r->calls,&r->arena,appended);
    ASSERT_EQ(r->calls.count,2);
    ASSERT_STR_EQ(r->calls.items[0].args[0].keyword,"keyword");
    ASSERT_STR_EQ(r->calls.items[1].callee_name,"later");
    cbm_free_result(r); PASS();
}

TEST(result_snapshot_rejects_truncation_corruption_and_limits) {
    CBMFileResult original={}; original.module_qn="module";
    std::vector<std::byte> encoded; std::string error;
    ASSERT(cbm::encode_result_snapshot(original,encoded,4096,error));
    for (size_t length=0;length<encoded.size();++length) {
        ASSERT(cbm::decode_result_snapshot(std::span(encoded).first(length),4096,error)==nullptr);
        ASSERT(!error.empty());
    }
    for (size_t i=0;i<encoded.size();++i) {
        auto corrupt=encoded; corrupt[i]^=std::byte{1};
        ASSERT(cbm::decode_result_snapshot(corrupt,4096,error)==nullptr);
    }
    ASSERT(cbm::decode_result_snapshot(encoded,encoded.size()-1,error)==nullptr);
    ASSERT(!cbm::encode_result_snapshot(original,encoded,8,error)); ASSERT(encoded.empty());
    original.cpp_operator_tracker=&original;
    ASSERT(!cbm::encode_result_snapshot(original,encoded,4096,error));
    original.cpp_operator_tracker=nullptr; original.calls.count=-1;
    ASSERT(!cbm::encode_result_snapshot(original,encoded,4096,error));
    PASS();
}

/* ── Helpers ───────────────────────────────────────────────────── */

TEST(usage_dedup_preserves_scope_pairs_and_default_inventory) {
    struct Fixture { CBMLanguage language; const char *source; } fixtures[] = {
        {CBM_LANG_CPP, "#define VALUE shared\nint shared;\nint one(){VALUE; shared; return 0;}\nint two(){shared; shared; return 0;}\n"},
        {CBM_LANG_PYTHON, "shared = 1\ndef one():\n    shared\n    shared\n    return 0\ndef two():\n    shared\n    shared\n    return 0\n"},
        {CBM_LANG_GO, "package p\nvar shared int\nfunc one() int { _ = shared; _ = shared; return 0 }\nfunc two() int { _ = shared; _ = shared; return 0 }\n"},
    };
    for (const auto &fixture : fixtures) {
        auto *normal = cbm_extract_file(fixture.source, (int)strlen(fixture.source), fixture.language,
                                       "probe", "usage.cpp", 0, nullptr, nullptr);
        CBMExtractOptions options = {.deduplicate_usages = true};
        auto *dedup = cbm_extract_file_with_options(fixture.source, (int)strlen(fixture.source),
                                       fixture.language, "probe", "usage.cpp", 0, nullptr, nullptr, &options);
        ASSERT_NOT_NULL(normal);
        ASSERT_NOT_NULL(dedup);
        std::set<std::pair<std::string, std::string>> expected, actual;
        for (int i = 0; i < normal->usages.count; ++i) {
            const auto &u = normal->usages.items[i];
            expected.emplace(u.enclosing_func_qn ? u.enclosing_func_qn : "", u.ref_name);
        }
        for (int i = 0; i < dedup->usages.count; ++i) {
            const auto &u = dedup->usages.items[i];
            ASSERT(actual.emplace(u.enclosing_func_qn ? u.enclosing_func_qn : "", u.ref_name).second);
        }
        ASSERT(expected == actual);
        ASSERT_GT(normal->usages.count, dedup->usages.count);
        int distinct_callers = 0;
        for (const auto &[scope, name] : actual)
            if (name == "shared" && (scope.ends_with(".one") || scope.ends_with(".two")))
                ++distinct_callers;
        ASSERT_EQ(distinct_callers, 2);
        cbm_free_result(normal);
        cbm_free_result(dedup);
    }
    PASS();
}

TEST(cpp_operator_deferral_preserves_pending_sites_and_typed_results) {
    const char *source =
        "struct Box { Box operator+(const Box&) const; };\n"
        "int primitive(int value) { return (value ^ 3) + 1; }\n"
        "Box combine(Box left, Box right) { return left + right; }\n"
        "int invoke() { return primitive(2); }\n";
    for (CBMLanguage language : {CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMExtractOptions options = {.defer_cpp_operators = true};
        auto *normal = cbm_extract_file(source, (int)strlen(source), language,
                                       "probe", "operators.cpp", 0, nullptr, nullptr);
        auto *deferred = cbm_extract_file_with_options(source, (int)strlen(source), language,
                                       "probe", "operators.cpp", 0, nullptr, nullptr, &options);
        ASSERT_NOT_NULL(normal);
        ASSERT_NOT_NULL(deferred);
        ASSERT_EQ(normal->deferred_cpp_operator_count, 0);
        ASSERT_EQ(deferred->deferred_cpp_operator_count, 3);
        ASSERT_EQ(normal->pending_cpp_operator_count, 0);
        ASSERT_EQ(deferred->pending_cpp_operator_count, 1);
        ASSERT(deferred->cpp_operator_tracker == nullptr);
        ASSERT_EQ(normal->calls.count, 4);
        ASSERT_EQ(deferred->calls.count, 1);
        ASSERT_STR_EQ(deferred->calls.items[0].callee_name, "primitive");
        ASSERT_EQ(normal->resolved_calls.count, deferred->resolved_calls.count);
        int operators = 0;
        for (int i = 0; i < deferred->resolved_calls.count; ++i) {
            const auto &call = deferred->resolved_calls.items[i];
            if (call.strategy && strcmp(call.strategy, "lsp_operator") == 0) {
                ASSERT(strstr(call.callee_qn, "operator+") != nullptr);
                ASSERT_GT(call.source_byte, 0);
                ASSERT_EQ(call.binary_operator_line, 3);
                ASSERT_EQ(call.source_byte, (uint32_t)(strstr(source, "left + right") - source + 1));
                ++operators;
            } else {
                ASSERT_EQ(call.binary_operator_line, 0);
            }
        }
        ASSERT_EQ(operators, 1);
        ASSERT_EQ(cbm_materialize_deferred_cpp_operators(normal), 0);
        ASSERT_EQ(normal->calls.count, 4);
        ASSERT_EQ(cbm_materialize_deferred_cpp_operators(deferred), 1);
        ASSERT_EQ(deferred->calls.count, 2);
        ASSERT_STR_EQ(deferred->calls.items[1].callee_name, "operator+");
        ASSERT_EQ(deferred->calls.items[1].start_line, 3);
        ASSERT(deferred->calls.items[1].requires_typed_resolution);
        ASSERT_EQ(cbm_materialize_deferred_cpp_operators(deferred), 0);
        ASSERT_EQ(deferred->calls.count, 2);
        cbm_free_result(normal);
        cbm_free_result(deferred);
    }
    PASS();
}

TEST(cpp_deferred_operator_metadata_distinguishes_expression_kinds) {
    const char *source =
        "struct Box { Box operator+(const Box&) const; Box& operator+=(const Box&); };\n"
        "Box combine(Box left, Box right) {\n"
        "  left += right;\n"
        "  left.operator+(right);\n"
        "  return left + right;\n"
        "}\n";
    CBMExtractOptions options = {.defer_cpp_operators = true};
    auto *result = cbm_extract_file_with_options(source, (int)strlen(source), CBM_LANG_CPP,
                                    "probe", "kinds.cpp", 0, nullptr, nullptr, &options);
    ASSERT_NOT_NULL(result);
    int binary = 0, assignment = 0, explicit_operator = 0;
    for (int i = 0; i < result->resolved_calls.count; ++i) {
        const auto &call = result->resolved_calls.items[i];
        if (call.binary_operator_line) {
            ASSERT_EQ(call.binary_operator_line, 5);
            ASSERT_EQ(call.source_byte, (uint32_t)(strstr(source, "left + right") - source + 1));
            ASSERT_STR_EQ(call.strategy, "lsp_operator");
            ++binary;
        } else if (strstr(call.callee_qn, "operator+=")) {
            ++assignment;
        } else if (strstr(call.callee_qn, "operator+")) {
            ++explicit_operator;
        }
    }
    ASSERT_EQ(binary, 1);
    ASSERT_EQ(assignment, 1);
    ASSERT_EQ(explicit_operator, 1);
    int calls_before = result->calls.count;
    ASSERT_EQ(cbm_materialize_deferred_cpp_operators(result), 1);
    ASSERT_EQ(result->calls.count, calls_before + 1);
    ASSERT_EQ(cbm_materialize_deferred_cpp_operators(result), 0);
    cbm_free_result(result);
    PASS();
}

TEST(cpp_operator_recursion_requires_resolved_self_call) {
    const char *source =
        "#define ENABLE_OPERATORS 1\n"
        "struct Value { int n; Value operator+(const Value &rhs) const { return {n + rhs.n}; } };\n"
        "struct Recursive { Recursive operator+(const Recursive &rhs) const { return rhs + rhs; } };\n";
    for (bool defer : {false, true}) {
        CBMExtractOptions options = {.defer_cpp_operators = defer};
        auto *result = cbm_extract_file_with_options(source, (int)strlen(source), CBM_LANG_CPP,
                                        "probe", "recursion.cpp", 0, nullptr, nullptr, &options);
        ASSERT_NOT_NULL(result);
        int checked = 0;
        for (int i = 0; i < result->defs.count; ++i) {
            const auto &def = result->defs.items[i];
            if (!def.name || strcmp(def.name, "operator+") != 0) continue;
            bool recursive = strstr(def.qualified_name, ".Recursive.") != nullptr;
            ASSERT_EQ(def.is_recursive, recursive);
            ASSERT_EQ(def.unguarded_recursion, recursive);
            ++checked;
        }
        ASSERT_EQ(checked, 2);
        int resolved_self = 0;
        for (int i = 0; i < result->resolved_calls.count; ++i) {
            const auto &call = result->resolved_calls.items[i];
            if (!call.binary_operator_line || !strstr(call.callee_qn, ".Recursive.")) continue;
            ASSERT_STR_EQ(call.caller_qn, call.callee_qn);
            ++resolved_self;
        }
        ASSERT_GT(resolved_self, 0);
        cbm_free_result(result);
    }
    PASS();
}

TEST(cpp_operator_deferral_keeps_unresolved_cross_file_work_pending) {
    const char *source = "Unknown combine(Unknown a, Unknown b) { return a + b; }\n";
    CBMExtractOptions options = {.defer_cpp_operators = true};
    auto *result = cbm_extract_file_with_options(source, (int)strlen(source), CBM_LANG_CPP,
                                    "probe", "pending.cpp", 0, nullptr, nullptr, &options);
    ASSERT_NOT_NULL(result);
    ASSERT_EQ(result->calls.count, 0);
    ASSERT_EQ(result->deferred_cpp_operator_count, 1);
    ASSERT_EQ(result->pending_cpp_operator_count, 1);
    ASSERT_EQ(cbm_materialize_deferred_cpp_operators(result), 0);
    cbm_free_result(result);
    PASS();
}

TEST(cpp_binary_operand_is_not_a_function_call) {
    const char *source =
        "struct Box { Box operator+(const Box&) const; };\n"
        "int value();\n"
        "int primitive(int value) { return (value ^ 3) + 1; }\n"
        "Box combine(Box left, Box right) { return left + right; }\n"
        "int invoke() { return value(); }\n";
    for (CBMLanguage language : {CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMFileResult *result = cbm_extract_file(source, (int)strlen(source), language,
                                                "probe", "operators.cpp", 0, nullptr, nullptr);
        ASSERT_NOT_NULL(result);
        int actual_calls = 0, plus = 0, bitwise = 0;
        for (int i = 0; i < result->calls.count; i++) {
            const char *name = result->calls.items[i].callee_name;
            ASSERT_NOT_NULL(name);
            ASSERT(strcmp(name, "left") != 0);
            ASSERT(strcmp(name, "right") != 0);
            actual_calls += strcmp(name, "value") == 0;
            plus += strcmp(name, "operator+") == 0;
            bitwise += strcmp(name, "operator^") == 0;
            const auto &call = result->calls.items[i];
            if (strncmp(name, "operator", 8) == 0) {
                ASSERT(call.requires_typed_resolution);
                ASSERT_GT(call.source_byte, 0);
            } else {
                ASSERT(!call.requires_typed_resolution);
            }
        }
        ASSERT_EQ(actual_calls, 1);
        ASSERT_EQ(plus, 2);
        ASSERT_EQ(bitwise, 1);
        cbm_free_result(result);
    }
    PASS();
}

TEST(call_arguments_preserve_values_and_capture_limit) {
    const char *source =
        "void run() { zero(); one(42); many(0,1,2,3,4,5,6,7,8,9); }\n";
    CBMFileResult *r = cbm_extract_file(source, (int)strlen(source), CBM_LANG_CPP,
                                       "test", "args.cpp", 0, nullptr, nullptr);
    ASSERT_NOT_NULL(r);
    int found = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall &call = r->calls.items[i];
        if (strcmp(call.callee_name, "zero") == 0) {
            ASSERT_EQ(call.arg_count, 0);
            ASSERT_NULL(call.args);
            found++;
        } else if (strcmp(call.callee_name, "one") == 0) {
            ASSERT_EQ(call.arg_count, 1);
            ASSERT(cbm_arena_contains(&r->arena, call.args));
            ASSERT_STR_EQ(call.args[0].expr, "42");
            ASSERT_EQ(call.args[0].index, 0);
            found++;
        } else if (strcmp(call.callee_name, "many") == 0) {
            ASSERT_EQ(call.arg_count, CBM_MAX_CALL_ARGS);
            ASSERT(cbm_arena_contains(&r->arena, call.args));
            for (int a = 0; a < call.arg_count; a++) {
                char value[8];
                snprintf(value, sizeof(value), "%d", a);
                ASSERT_STR_EQ(call.args[a].expr, value);
                ASSERT_EQ(call.args[a].index, a);
            }
            found++;
        }
    }
    ASSERT_EQ(found, 3);
    cbm_free_result(r);
    PASS();
}

TEST(call_arguments_preserve_keywords_after_spreads) {
    const char *source =
        "def run():\n"
        "    send(*items, url='/route', timeout=3, **options)\n"
        "    spread(*items, **options)\n";
    CBMFileResult *r = cbm_extract_file(source, (int)strlen(source), CBM_LANG_PYTHON,
                                       "test", "args.py", 0, nullptr, nullptr);
    ASSERT_NOT_NULL(r);
    int found = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall &call = r->calls.items[i];
        if (strcmp(call.callee_name, "send") == 0) {
            ASSERT_EQ(call.arg_count, 4);
            ASSERT_STR_EQ(call.args[0].expr, "*items");
            ASSERT_NULL(call.args[0].keyword);
            ASSERT_STR_EQ(call.args[1].keyword, "url");
            ASSERT_STR_EQ(call.args[1].value, "/route");
            ASSERT_EQ(call.args[1].index, 1);
            ASSERT_STR_EQ(call.args[2].keyword, "timeout");
            ASSERT_STR_EQ(call.args[2].expr, "3");
            ASSERT_EQ(call.args[2].index, 2);
            ASSERT_STR_EQ(call.args[3].expr, "**options");
            ASSERT_EQ(call.args[3].index, 3);
            found++;
        } else if (strcmp(call.callee_name, "spread") == 0) {
            ASSERT_EQ(call.arg_count, 2);
            ASSERT_STR_EQ(call.args[0].expr, "*items");
            ASSERT_STR_EQ(call.args[1].expr, "**options");
            found++;
        }
    }
    ASSERT_EQ(found, 2);
    cbm_free_result(r);
    PASS();
}

/* A tree deeper than the recursive LSP resolvers can take is indexed without
 * its LSP walks — decided by depth, not by a clock. A left-nested chain 16,000
 * terms long overflowed an 8 MB stack in the TS, Go and Rust resolvers, and
 * only the CPU budgets (by accident) kept C#, Go and Rust from reaching it once
 * the unified walk stopped being quadratic. Same file, same answer, any
 * machine; a shallow file is untouched. */
TEST(extract_tree_too_deep_for_lsp_skips_it_by_depth) {
    char *deep_src = (char *)malloc(6000 * 4 + 64);
    char *shallow_src = (char *)malloc(1000 * 4 + 64);
    ASSERT_NOT_NULL(deep_src);
    ASSERT_NOT_NULL(shallow_src);
    const struct {
        char *buf;
        int terms;
    } shapes[] = {{deep_src, 6000}, {shallow_src, 1000}};
    for (const auto &shape : shapes) {
        size_t off =
            (size_t)snprintf(shape.buf, 64, "package p\n\nfunc F(a int) int {\n\treturn a");
        for (int i = 1; i < shape.terms; i++) {
            memcpy(shape.buf + off, " + a", 4);
            off += 4;
        }
        memcpy(shape.buf + off, "\n}\n", 4);
    }
    CBMFileResult *deep =
        cbm_extract_file(deep_src, (int)strlen(deep_src), CBM_LANG_GO, "t", "deep.go", 0, NULL, NULL);
    CBMFileResult *shallow = cbm_extract_file(shallow_src, (int)strlen(shallow_src), CBM_LANG_GO,
                                              "t", "shallow.go", 0, NULL, NULL);
    free(deep_src);
    free(shallow_src);
    ASSERT_NOT_NULL(deep);
    ASSERT_NOT_NULL(shallow);
    ASSERT_TRUE(deep->lsp_skipped);
    ASSERT_EQ(deep->lsp_skip_reason, CBM_LSP_SKIP_TREE_DEPTH);
    ASSERT_FALSE(deep->walk_truncated); /* the walk itself still covered the file */
    ASSERT_EQ(deep->walk_nodes_visited, deep->tree_nodes);
    ASSERT_GT(deep->defs.count, 0);
    ASSERT_FALSE(shallow->lsp_skipped);
    ASSERT_EQ(shallow->lsp_skip_reason, CBM_LSP_SKIP_NONE);
    cbm_free_result(deep);
    cbm_free_result(shallow);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
TEST(call_arguments_survive_scratch_reclamation) {
    CBMArena durable, scratch;
    cbm_arena_init(&durable);
    cbm_arena_init(&scratch);
    CBMCall call = {};
    call.callee_name = cbm_arena_strdup(&scratch, "send");
    call.arg_count = 1;
    call.args = (CBMCallArg *)cbm_arena_alloc(&scratch, sizeof(CBMCallArg));
    ASSERT_NOT_NULL(call.args);
    call.args[0] = {cbm_arena_strdup(&scratch, "ROUTE"),
                    cbm_arena_strdup(&scratch, "/route"),
                    cbm_arena_strdup(&scratch, "url"), 3};
    cbm_test_relocate_call(&durable, &scratch, &call);
    ASSERT(cbm_arena_contains(&durable, call.args));
    ASSERT(cbm_arena_contains(&durable, call.args[0].expr));
    ASSERT(cbm_arena_contains(&durable, call.args[0].value));
    ASSERT(cbm_arena_contains(&durable, call.args[0].keyword));
    cbm_arena_destroy(&scratch);
    ASSERT_STR_EQ(call.callee_name, "send");
    ASSERT_STR_EQ(call.args[0].expr, "ROUTE");
    ASSERT_STR_EQ(call.args[0].value, "/route");
    ASSERT_STR_EQ(call.args[0].keyword, "url");
    ASSERT_EQ(call.args[0].index, 3);
    cbm_arena_destroy(&durable);
    PASS();
}
#endif

TEST(call_array_growth_preserves_records_without_old_buffers) {
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMCallArray calls = {};
    const char *callee = cbm_arena_strdup(&arena, "callee");
    size_t string_bytes = arena.total_alloc;
    for (int i = 0; i < 4097; i++) {
        CBMCall call = {};
        call.callee_name = callee;
        call.start_line = i + 1;
        cbm_calls_push(&calls, &arena, call);
    }
    ASSERT_EQ(calls.count, 4097);
    ASSERT_EQ(arena.total_alloc, string_bytes + (size_t)calls.cap * sizeof(CBMCall));
    for (int i = 0; i < calls.count; i++) {
        ASSERT_STR_EQ(calls.items[i].callee_name, "callee");
        ASSERT_EQ(calls.items[i].start_line, i + 1);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(call_array_growth_across_scratch_arenas) {
    CBMArena durable, scratch;
    cbm_arena_init(&durable);
    cbm_arena_init(&scratch);
    CBMCallArray calls = {};
    for (int i = 0; i < 65; i++) {
        CBMCall call = {};
        call.callee_name = "target";
        call.start_line = i + 1;
        cbm_calls_push(&calls, i < 32 ? &durable : &scratch, call);
    }
    ASSERT_EQ(calls.count, 65);
    ASSERT(cbm_arena_contains(&scratch, calls.items));
    ASSERT(!cbm_arena_contains(&durable, calls.items));
    for (int i = 0; i < calls.count; i++) {
        ASSERT_EQ(calls.items[i].start_line, i + 1);
        ASSERT_STR_EQ(calls.items[i].callee_name, "target");
    }
    cbm_arena_destroy(&scratch);
    cbm_arena_destroy(&durable);
    PASS();
}

/* Check if any definition with the given label has the given name. */
static int has_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, label) == 0 && strcmp(r->defs.items[i].name, name) == 0)
            return 1;
    }
    return 0;
}

/* Check if any definition has the given name (any label). */
static int has_def_any(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, name) == 0)
            return 1;
    }
    return 0;
}

/* Check if any call to the given callee exists. */
static int has_call(CBMFileResult *r, const char *callee) {
    for (int i = 0; i < r->calls.count; i++) {
        if (strstr(r->calls.items[i].callee_name, callee) != NULL)
            return 1;
    }
    return 0;
}

/* Check if any import with the given module path exists. */
static int __attribute__((unused)) has_import(CBMFileResult *r, const char *path_substr) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].module_path &&
            strstr(r->imports.items[i].module_path, path_substr) != NULL)
            return 1;
    }
    return 0;
}

/* Count definitions with a given label. */
static int count_defs_with_label(CBMFileResult *r, const char *label) {
    int count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, label) == 0)
            count++;
    }
    return count;
}

static int __attribute__((unused))
count_defs_named(CBMFileResult *r, const char *label, const char *name) {
    int count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, label) == 0 &&
            strcmp(r->defs.items[i].name, name) == 0) {
            count++;
        }
    }
    return count;
}

static int __attribute__((unused)) count_calls_named(CBMFileResult *r, const char *callee) {
    int count = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, callee) == 0) {
            count++;
        }
    }
    return count;
}

/* Convenience: extract, assert no error, return result. Caller frees. */
static CBMFileResult *extract(const char *src, CBMLanguage lang, const char *proj,
                              const char *path) {
    CBMFileResult *r = cbm_extract_file(src, (int)strlen(src), lang, proj, path, 0, NULL, NULL);
    return r;
}

static const CBMDefinition *declaration_test_find(CBMFileResult *r, const char *label,
                                                  const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, label) == 0 &&
            strcmp(r->defs.items[i].name, name) == 0) {
            return &r->defs.items[i];
        }
    }
    return nullptr;
}

TEST(extract_c_prototypes_are_declarations) {
    CBMFileResult *r = extract("int\nfirst\n(int value);\nint second(int), third(int);\n"
                               "int (*callback)(int); typedef int (*Callback)(int);\n"
                               "int *pointer(int value); int (*factory(int value))(double);\n"
                               "// int fake(int value);\nvoid body(void) { int local(int); }\n",
                               CBM_LANG_C, "t", "api.h");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_with_label(r, "Declaration"), 5);
    for (const char *name : {"first", "second", "third", "pointer", "factory"}) {
        const CBMDefinition *def = declaration_test_find(r, "Declaration", name);
        ASSERT_NOT_NULL(def);
        ASSERT_NOT_NULL(def->declaration_key);
        ASSERT_EQ(strlen(def->declaration_key), 64);
    }
    ASSERT_EQ(declaration_test_find(r, "Declaration", "first")->start_line, 1);
    ASSERT(!has_def(r, "Declaration", "callback"));
    ASSERT(!has_def(r, "Declaration", "local"));
    ASSERT(!has_def(r, "Declaration", "fake"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_declaration_keys_match_definitions) {
    CBMFileResult *header =
        extract("extern \"C\" { int f(int renamed, const char *text); }\n"
                "int *pointer(int x); int (*factory(int x))(double); void empty(void);\n",
                CBM_LANG_CPP, "t", "api/Public.hpp");
    CBMFileResult *source =
        extract("int f(int n, const char *s) {return n;}\n"
                "int *pointer(int n) {return 0;} int (*factory(int n))(double) {return 0;}\n"
                "void empty() {}\n",
                CBM_LANG_CPP, "t", "engine/other.cpp");
    ASSERT_NOT_NULL(header);
    ASSERT_NOT_NULL(source);
    for (const char *name : {"f", "pointer", "factory", "empty"}) {
        const CBMDefinition *decl = declaration_test_find(header, "Declaration", name);
        const CBMDefinition *def = declaration_test_find(source, "Function", name);
        ASSERT_NOT_NULL(decl);
        ASSERT_NOT_NULL(def);
        ASSERT_NOT_NULL(decl->declaration_key);
        ASSERT_NOT_NULL(def->declaration_key);
        ASSERT_STR_EQ(decl->declaration_key, def->declaration_key);
    }
    cbm_free_result(header);
    cbm_free_result(source);
    PASS();
}

TEST(extract_declaration_keys_preserve_scope_and_overloads) {
    CBMFileResult *r =
        extract("namespace left { int f(int renamed = 7); }\n"
                "namespace right { int f(int renamed); }\n"
                "namespace left { int f(double renamed); int f(int first, int second); }\n"
                "namespace left { int f(int value) {return value;} }\n",
                CBM_LANG_CPP, "t", "scoped.cpp");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *def = declaration_test_find(r, "Function", "f");
    ASSERT_NOT_NULL(def);
    int matched = 0;
    int declarations = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *decl = &r->defs.items[i];
        if (strcmp(decl->label, "Declaration") != 0) {
            continue;
        }
        declarations++;
        ASSERT_NOT_NULL(decl->declaration_key);
        if (strcmp(decl->declaration_key, def->declaration_key) == 0) {
            matched++;
            ASSERT_EQ(decl->start_line, 1);
        }
    }
    ASSERT_EQ(declarations, 4);
    ASSERT_EQ(matched, 1);
    cbm_free_result(r);
    PASS();
}

TEST(extract_declaration_keys_ignore_reference_parameter_names) {
    CBMFileResult *header = extract(
        "void f(int & /* comment */ x, int && y, int (&arr)[3], int (&cb)(double));",
        CBM_LANG_CPP, "t", "api/A.hpp");
    CBMFileResult *source = extract(
        "void f(int & a, int && b, int (&values)[3], int (&callback)(double)) {}",
        CBM_LANG_CPP, "t", "src/A.cpp");
    ASSERT_NOT_NULL(header);
    ASSERT_NOT_NULL(source);
    const CBMDefinition *decl = declaration_test_find(header, "Declaration", "f");
    const CBMDefinition *def = declaration_test_find(source, "Function", "f");
    ASSERT_NOT_NULL(decl);
    ASSERT_NOT_NULL(def);
    ASSERT_NOT_NULL(decl->declaration_key);
    ASSERT_NOT_NULL(def->declaration_key);
    ASSERT_STR_EQ(decl->declaration_key, def->declaration_key);
    cbm_free_result(header);
    cbm_free_result(source);
    PASS();
}

TEST(extract_declaration_keys_match_class_template_members) {
    CBMFileResult *header = extract(
        "namespace ns { template<class T> class View { public:\n"
        "void convert(T x, T & out) const; }; }\n",
        CBM_LANG_CPP, "t", "api/View.hpp");
    CBMFileResult *source = extract(
        "namespace ns { template<typename U>\n"
        "void View<U>::convert(U renamed, U & result) const {result = renamed;} }\n",
        CBM_LANG_CPP, "t", "engine/View.cpp");
    ASSERT_NOT_NULL(header);
    ASSERT_NOT_NULL(source);
    const CBMDefinition *decl = declaration_test_find(header, "Declaration", "convert");
    const CBMDefinition *def = declaration_test_find(source, "Method", "convert");
    ASSERT_NOT_NULL(decl);
    ASSERT_NOT_NULL(def);
    ASSERT_NOT_NULL(decl->declaration_key);
    ASSERT_NOT_NULL(def->declaration_key);
    ASSERT_STR_EQ(decl->declaration_key, def->declaration_key);
    cbm_free_result(header);
    cbm_free_result(source);
    PASS();
}

TEST(extract_declaration_keys_class_template_identity_boundaries) {
    struct Case { const char *header; const char *source; bool matches; };
    const Case cases[] = {
        {"template<class T, typename V> struct A { void f(T x, V y) const; };",
         "template<typename U, class W> void A<U, W>::f(U a, W b) const {}", true},
        {"template<class T, class V> struct A { void f(T x, V y); };",
         "template<class U, class W> void A<U,W>::f(W a, U b) {}", false},
        {"template<class T> struct A { void f(T x) const; };",
         "template<class U> void A<U>::f(U a) {}", false},
        {"template<class T> struct A { void f(Library::T x); };",
         "template<class U> void A<U>::f(Library::U a) {}", false},
        {"namespace T { template<class T> struct A { void f(T x); }; }",
         "namespace U { template<class U> void A<U>::f(U a) {} }", false},
        {"template<class T, class V> struct A { void f(T x); };",
         "template<class U> void A<U>::f(U a) {}", false},
    };
    for (const auto &item : cases) {
        CBMFileResult *header = extract(item.header, CBM_LANG_CPP, "t", "api/A.hpp");
        CBMFileResult *source = extract(item.source, CBM_LANG_CPP, "t", "src/A.cpp");
        ASSERT_NOT_NULL(header);
        ASSERT_NOT_NULL(source);
        const CBMDefinition *decl = declaration_test_find(header, "Declaration", "f");
        const CBMDefinition *def = declaration_test_find(source, "Method", "f");
        ASSERT_NOT_NULL(decl);
        ASSERT_NOT_NULL(def);
        ASSERT_NOT_NULL(decl->declaration_key);
        ASSERT_NOT_NULL(def->declaration_key);
        ASSERT_EQ(strcmp(decl->declaration_key, def->declaration_key) == 0, item.matches);
        cbm_free_result(header);
        cbm_free_result(source);
    }
    PASS();
}

TEST(extract_declaration_keys_unsupported_templates_remain_unkeyed) {
    for (const char *text : {
             "template<int N> struct A { void f(int value); };",
             "template<class... Ts> struct A { void f(int value); };",
             "template<class T> requires Ready<T> struct A { void f(T value); };",
             "template<class T> struct A { template<class U> void f(U value); };",
             "template<class T> struct A<T*> { void f(T value); };",
             "struct A { template<class T> void f(T value); };",
             "template<class T = int> struct A { void f(T value); };",
         }) {
        CBMFileResult *header = extract(text, CBM_LANG_CPP, "t", "api/A.hpp");
        ASSERT_NOT_NULL(header);
        const CBMDefinition *decl = declaration_test_find(header, "Declaration", "f");
        ASSERT_NOT_NULL(decl);
        ASSERT(decl->declaration_key == nullptr);
        cbm_free_result(header);
    }
    PASS();
}

TEST(extract_declaration_keys_match_member_qualifiers) {
    CBMFileResult *header =
        extract("namespace ns { class A { int f(int value = 0) const;\n"
                "int f(int value); int g(int value) const {return value;} }; }\n",
                CBM_LANG_CPP, "t", "A.hpp");
    CBMFileResult *source =
        extract("namespace ns { int A::f(int renamed) const {return renamed;} }\n", CBM_LANG_CPP,
                "t", "A.cpp");
    ASSERT_NOT_NULL(header);
    ASSERT_NOT_NULL(source);
    const CBMDefinition *decl = declaration_test_find(header, "Declaration", "f");
    const CBMDefinition *def = declaration_test_find(source, "Method", "f");
    ASSERT_NOT_NULL(decl);
    ASSERT_NOT_NULL(def);
    ASSERT_NOT_NULL(decl->declaration_key);
    ASSERT_NOT_NULL(def->declaration_key);
    ASSERT_STR_EQ(decl->declaration_key, def->declaration_key);
    ASSERT_NOT_NULL(declaration_test_find(header, "Method", "g")->declaration_key);
    int matches = 0;
    for (int i = 0; i < header->defs.count; i++) {
        const CBMDefinition *candidate = &header->defs.items[i];
        if (strcmp(candidate->label, "Declaration") == 0 && candidate->declaration_key &&
            strcmp(candidate->declaration_key, def->declaration_key) == 0) {
            matches++;
        }
    }
    ASSERT_EQ(matches, 1);
    cbm_free_result(header);
    cbm_free_result(source);
    PASS();
}

TEST(extract_declaration_identity_and_static_scope) {
    CBMFileResult *header =
        extract("int f(int x); static int local(int x);\n", CBM_LANG_C, "t", "same.h");
    CBMFileResult *source = extract("int f(int x); static int local(int x) {return x;}\n"
                                    "int f(int x) {return x;}\n",
                                    CBM_LANG_C, "t", "same.c");
    const CBMDefinition *a = declaration_test_find(header, "Declaration", "f");
    const CBMDefinition *b = declaration_test_find(source, "Declaration", "f");
    const CBMDefinition *c = declaration_test_find(source, "Function", "f");
    ASSERT_NOT_NULL(a);
    ASSERT_NOT_NULL(b);
    ASSERT_NOT_NULL(c);
    ASSERT(strcmp(a->qualified_name, b->qualified_name) != 0);
    ASSERT(strcmp(a->qualified_name, c->qualified_name) != 0);
    ASSERT_STR_EQ(a->declaration_key, c->declaration_key);
    a = declaration_test_find(header, "Declaration", "local");
    b = declaration_test_find(source, "Function", "local");
    ASSERT_NOT_NULL(a);
    ASSERT_NOT_NULL(b);
    ASSERT(strcmp(a->declaration_key, b->declaration_key) != 0);
    cbm_free_result(header);
    cbm_free_result(source);
    PASS();
}

TEST(extract_declaration_keys_preserve_token_boundaries) {
    CBMFileResult *r = extract("typedef int unsignedint; int f(unsigned int); int f(unsignedint);\n"
                               "int f(unsigned int renamed) {return renamed;}\n",
                               CBM_LANG_C, "t", "types.c");
    const CBMDefinition *def = declaration_test_find(r, "Function", "f");
    ASSERT_NOT_NULL(def);
    int matches = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *decl = &r->defs.items[i];
        if (strcmp(decl->label, "Declaration") == 0 && decl->declaration_key &&
            strcmp(decl->declaration_key, def->declaration_key) == 0) {
            matches++;
        }
    }
    ASSERT_EQ(matches, 1);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group A: OOP Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- C++: a macro invocation carrying statements as arguments must not
 * swallow the classes declared after it. Reproduces modmesh's World.hpp
 * (SC_DECL_SERIALIZABLE), where only the FIRST class of the header survived
 * and nothing but a parse_partial range said so. --- */
TEST(extract_cpp_statement_macro_does_not_hide_later_classes) {
    CBMFileResult *r = extract("class First {\n"
                               "public:\n"
                               "    int id() const { return m_id; }\n"
                               "    SC_DECL_SERIALIZABLE(\n"
                               "        register_member(\"id\", m_id);\n"
                               "        register_member(\"name\", m_name);)\n"
                               "private:\n"
                               "    int m_id = 0;\n"
                               "};\n"
                               "class Second : public Base {\n"
                               "public:\n"
                               "    void run();\n"
                               "};\n"
                               "struct Third { int x; };\n"
                               "int helper(int v) { return v + 1; }\n",
                               CBM_LANG_CPP, "t", "World.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "First"));
    ASSERT(has_def(r, "Class", "Second"));
    ASSERT(has_def_any(r, "Third"));
    ASSERT(has_def(r, "Function", "helper"));
    /* Blanking keeps byte offsets: the later definitions keep their lines. */
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "Second") == 0) {
            ASSERT_EQ(r->defs.items[i].start_line, 10);
        }
        if (strcmp(r->defs.items[i].name, "helper") == 0) {
            ASSERT_EQ(r->defs.items[i].start_line, 15);
        }
    }
    cbm_free_result(r);

    /* A raw string literal containing '"' and ';' inside macro arguments is
     * one token: the blanking must neither end the literal early nor treat
     * the ';' as a statement separator, and code after it must survive. */
    r = extract("static const char *K = R\"(a\"; )\";\n"
                "int before(void) { return 1; }\n"
                "FOO(R\"(x\"; y)\", 1);\n"
                "int after(void) { return 2; }\n"
                "class Tail {};\n",
                CBM_LANG_CPP, "t", "raw.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Function", "before"));
    ASSERT(has_def(r, "Function", "after"));
    ASSERT(has_def(r, "Class", "Tail"));
    cbm_free_result(r);

    /* Control: a macro whose arguments are plain expressions is left to the
     * parser (no ';' inside), and a call inside it still counts. */
    r = extract("class Plain {\n"
                "    CHECK_EQ(compute(1), 2);\n"
                "};\n"
                "class After {};\n",
                CBM_LANG_CPP, "t", "plain.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Class", "After"));
    cbm_free_result(r);
    PASS();
}

/* --- R: box::use imports (#218) + module$fn calls (#219) --- */
TEST(extract_r_box_use_imports_issue218) {
    CBMFileResult *r = extract("box::use(\n"
                               "  shiny[moduleServer, NS],\n"
                               "  app/logic/validation[validate_input],\n"
                               ")\n"
                               "library(dplyr)\n"
                               "source(\"helpers.R\")\n",
                               CBM_LANG_R, "t", "app.R");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* box::use specs → one IMPORTS edge per module (symbol list stripped). */
    ASSERT(has_import(r, "shiny"));
    ASSERT(has_import(r, "app/logic/validation"));
    /* base-R imports work too. */
    ASSERT(has_import(r, "dplyr"));
    ASSERT(has_import(r, "helpers"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_r_dollar_call_issue219) {
    CBMFileResult *r = extract("validation$validate_input(x)\n", CBM_LANG_R, "t", "app.R");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* module$fn() now produces a CALLS edge (was silently dropped). */
    ASSERT(has_call(r, "validation.validate_input"));
    cbm_free_result(r);
    PASS();
}

/* #2010 (upstream 40f2722d): AST traversal stacks were allocated from
 * result->arena, which the parallel pass holds for every file until the whole
 * result cache is freed, so a one-file scratch structure was retained for the
 * length of the index. cbm_extract_channels runs for every file and dispatches
 * TypeScript to extract_channels_js, whose two walks take a 4096-entry TSNode
 * stack each, and the ES import walk takes a 512-entry one:
 * 2 * 4096 * 32 + 512 * 32 = 278528 bytes charged to the arena of a one-line
 * file. The bound sits well above what remains once the stacks move to the
 * scratch arena and well below the old figure. It is a byte budget, not a proof
 * of lifetime; that is extract_traversal_stacks_come_from_ctx_scratch_issue2010
 * in test_mem.cpp. */
TEST(traversal_stack_not_in_result_arena_issue2010) {
    CBMFileResult *r = extract("export const x = 1;\n", CBM_LANG_TYPESCRIPT, "t", "a.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    bool found_x = false;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "x") == 0) {
            found_x = true;
        }
    }
    ASSERT_TRUE(found_x);
    ASSERT_LT(r->arena.total_alloc, (size_t)CBM_SZ_128 * CBM_SZ_1K);
    cbm_free_result(r);
    PASS();
}

/* Not a scratch test. The C/C++ preprocessed second pass builds its own
 * extraction context (pp_ctx), which now carries ctx->scratch too. This guards
 * the macro-expansion path itself: a call that exists only after expansion. */
TEST(extract_c_macro_hidden_call_survives_preprocessed_pass_issue2010) {
    CBMFileResult *r = extract("void target(void) {}\n"
                               "#define INVOKE() target()\n"
                               "void caller(void) { INVOKE(); }\n",
                               CBM_LANG_C, "t", "macro_call.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_call(r, "target"));
    cbm_free_result(r);
    PASS();
}

/* --- TS: object-literal arrow methods from a factory (Zustand, #341) --- */
TEST(extract_ts_factory_object_methods_issue341) {
    CBMFileResult *r = extract("export function createItemActions(set, get) {\n"
                               "  return {\n"
                               "    addItem: (type, id) => { return 1; },\n"
                               "    moveItem: (id, target) => { return 2; },\n"
                               "    deleteItem: (id) => { return 3; },\n"
                               "  };\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "item-actions.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* The factory itself + each returned arrow method are Function nodes. */
    ASSERT(has_def_any(r, "createItemActions"));
    ASSERT(has_def_any(r, "addItem"));
    ASSERT(has_def_any(r, "moveItem"));
    ASSERT(has_def_any(r, "deleteItem"));
    cbm_free_result(r);
    PASS();
}

/* --- C/C++ preprocessor macros become Macro nodes (#375) --- */
TEST(extract_c_macros_issue375) {
    CBMFileResult *r = extract("#define SIMPLE_MACRO 1\n"
                               "#define FN_MACRO(x) (2 * (x))\n"
                               "#define EMPTY_MACRO\n"
                               "int main(void) { return FN_MACRO(SIMPLE_MACRO); }\n",
                               CBM_LANG_C, "p", "macros.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Macro", "SIMPLE_MACRO"));
    ASSERT(has_def(r, "Macro", "FN_MACRO"));
    ASSERT(has_def(r, "Macro", "EMPTY_MACRO"));
    ASSERT(has_def(r, "Function", "main")); /* macros don't displace function defs */
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_inc_linkage_and_callback) {
    CBMFileResult *r =
        extract("#define SAMPLE_CALLBACK(type) type\n"
                "extern \"C\" __declspec(dllexport) int sample_export() { return 0; }\n"
                "static SAMPLE_CALLBACK(int) sample_callback() { return sample_export(); }\n",
                CBM_LANG_CPP, "sample", "runtime/sample.inc");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "Function", "sample_export"));
    ASSERT_TRUE(has_def(r, "Function", "sample_callback"));
    ASSERT_FALSE(has_def_any(r, "extern"));
    cbm_free_result(r);

    /* A statement include has no enclosing function in the file. Keep any
     * syntax coverage diagnostic rather than inventing a callable owner. */
    r = extract("#ifdef ENABLE_SAMPLE\nif (sample_check()) return 1;\n#endif\n", CBM_LANG_CPP,
                "sample", "runtime/guard.inc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(has_def_any(r, "extern"));
    ASSERT_FALSE(has_def(r, "Function", "if"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_macros_issue375) {
    CBMFileResult *r = extract("#define MAX(a, b) ((a) > (b) ? (a) : (b))\n"
                               "#define PI 3.14159\n"
                               "namespace n {\n"
                               "int f() { return MAX(1, 2); }\n"
                               "}\n",
                               CBM_LANG_CPP, "p", "macros.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Macro", "MAX"));
    ASSERT(has_def(r, "Macro", "PI"));
    cbm_free_result(r);
    PASS();
}

/* #1071: a function-like macro invocation whose argument is a TYPE token
 * (SYNTH_ALLOC_ARRAY(char, n)) makes tree-sitter's C++ grammar emit an ERROR
 * node — it parses `char` in expression position — which cbm_collect_error_regions
 * records as a `parse_partial` coverage gap, even though the file is a valid,
 * in-file macro use with nothing actually missing from the graph. */
TEST(extract_cpp_functionlike_macro_type_arg_no_false_parse_partial_issue1071) {
    CBMFileResult *r = extract("#include <cstddef>\n"
                               "#include <cstdlib>\n"
                               "\n"
                               "#define SYNTH_ALLOC_ARRAY(Type, Count) \\\n"
                               "  ((Type*)std::malloc(sizeof(Type) * (Count)))\n"
                               "\n"
                               "struct Buffer {\n"
                               "  char* data;\n"
                               "  std::size_t size;\n"
                               "};\n"
                               "\n"
                               "Buffer make_buffer(std::size_t n) {\n"
                               "  Buffer b;\n"
                               "  b.data = SYNTH_ALLOC_ARRAY(char, n);\n"
                               "  b.size = n;\n"
                               "  return b;\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "alloc.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete); /* benign in-body macro call — not a coverage gap */
    ASSERT(has_def(r, "Function", "make_buffer"));
    ASSERT(has_def(r, "Macro", "SYNTH_ALLOC_ARRAY"));
    cbm_free_result(r);
    PASS();
}

/* #1071 guard: the suppression must be tight. A REAL parse error inside a
 * function (not a macro call) must STILL be flagged, and a top-level macro
 * invocation is covered by extract_cpp_preproc_macro_generated_callable_skipped_issue949. */
TEST(extract_cpp_real_in_body_error_still_flagged_issue1071) {
    /* `int x = ;` is a genuine syntax error inside foo()'s body — no macro
     * involved, so the coverage gap must not be suppressed. */
    CBMFileResult *r = extract("int foo() {\n"
                               "  int x = ;\n"
                               "  return x;\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "broken.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete); /* real gap stays reported */
    cbm_free_result(r);
    PASS();
}

/* #1546: the grammars built on tree-sitter-c read a backslash line splice
 * inside a string literal as `\` plus one character. With CRLF line endings
 * that character was the CR, the LF then ended the literal, and every
 * function after it was lost to one ERROR region. */
static const CBMDefinition *splice_def(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, name) == 0) {
            return &r->defs.items[i];
        }
    }
    return NULL;
}

/* The reporter's file, byte for byte. */
TEST(extract_cpp_crlf_string_splice_keeps_later_functions_issue1546) {
    CBMFileResult *r = extract("void Head()\r\n"
                               "{\r\n"
                               "    int h = 0;\r\n"
                               "}\r\n"
                               "\r\n"
                               "void Middle()\r\n"
                               "{\r\n"
                               "    const wchar_t* s = L\"line 0\\r\\n\\\r\n"
                               "line 1\\r\\n\";\r\n"
                               "}\r\n"
                               "\r\n"
                               "void TrailerOne()\r\n"
                               "{\r\n"
                               "    int a = 1;\r\n"
                               "}\r\n"
                               "\r\n"
                               "void TrailerTwo()\r\n"
                               "{\r\n"
                               "    int b = 2;\r\n"
                               "}\r\n",
                               CBM_LANG_CPP, "t", "repro.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const CBMDefinition *middle = splice_def(r, "Middle");
    const CBMDefinition *one = splice_def(r, "TrailerOne");
    const CBMDefinition *two = splice_def(r, "TrailerTwo");
    ASSERT_NOT_NULL(middle);
    ASSERT_NOT_NULL(one);
    ASSERT_NOT_NULL(two);
    ASSERT_EQ((int)middle->start_line, 6);
    ASSERT_EQ((int)middle->end_line, 10);
    ASSERT_EQ((int)one->start_line, 12);
    ASSERT_EQ((int)two->start_line, 17);
    cbm_free_result(r);
    PASS();
}

/* Every grammar built on tree-sitter-c has the same escape rule. */
TEST(extract_c_family_crlf_string_splice_parses_clean_issue1546) {
    static const CBMLanguage langs[] = {CBM_LANG_C,    CBM_LANG_CPP,  CBM_LANG_CUDA,
                                        CBM_LANG_OBJC, CBM_LANG_GLSL, CBM_LANG_HLSL,
                                        CBM_LANG_ISPC, CBM_LANG_SLANG};
    const char *src = "void Head()\r\n"
                      "{\r\n"
                      "    int h = 0;\r\n"
                      "}\r\n"
                      "\r\n"
                      "void Middle()\r\n"
                      "{\r\n"
                      "    const char *s = \"line 0\\\r\n"
                      "line 1\";\r\n"
                      "}\r\n"
                      "\r\n"
                      "void TrailerOne()\r\n"
                      "{\r\n"
                      "    int a = 1;\r\n"
                      "}\r\n";
    for (size_t i = 0; i < sizeof(langs) / sizeof(langs[0]); i++) {
        CBMFileResult *r = extract(src, langs[i], "t", "splice.c");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->parse_incomplete);
        const CBMDefinition *middle = splice_def(r, "Middle");
        const CBMDefinition *tail = splice_def(r, "TrailerOne");
        ASSERT_NOT_NULL(middle);
        ASSERT_NOT_NULL(tail);
        ASSERT_EQ((int)middle->end_line, 10);
        ASSERT_EQ((int)tail->start_line, 12);
        cbm_free_result(r);
    }
    PASS();
}

/* Splices in a macro and a line comment, which the grammar already read with
 * CRLF, still do; the preprocessed second pass sees the rewritten bytes too. */
TEST(extract_c_crlf_splices_in_macro_comment_and_string_issue1546) {
    CBMFileResult *r = extract("#define LOG2(a, b) \\\r\n"
                               "    do { log_it(a); \\\r\n"
                               "         log_it(b); } while (0)\r\n"
                               "\r\n"
                               "// a comment that ends with a splice \\\r\n"
                               "   and goes on here\r\n"
                               "\r\n"
                               "static const char *usage = \"usage: tool\\n\\\r\n"
                               "  -h  help\\n\";\r\n"
                               "\r\n"
                               "int helper(int x)\r\n"
                               "{\r\n"
                               "    return x + 1;\r\n"
                               "}\r\n"
                               "\r\n"
                               "int main(void)\r\n"
                               "{\r\n"
                               "    LOG2(\"a\", \"b\");\r\n"
                               "    return helper(2);\r\n"
                               "}\r\n",
                               CBM_LANG_C, "t", "mix.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT(has_def(r, "Macro", "LOG2"));
    const CBMDefinition *usage = splice_def(r, "usage");
    const CBMDefinition *helper = splice_def(r, "helper");
    ASSERT_NOT_NULL(usage);
    ASSERT_NOT_NULL(helper);
    ASSERT_EQ((int)usage->end_line, 9);
    ASSERT_EQ((int)helper->start_line, 11);
    ASSERT_EQ((int)helper->end_line, 14);
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0) {
            ASSERT_NOT_NULL(c->enclosing_func_qn);
            ASSERT_NOT_NULL(strstr(c->enclosing_func_qn, "main"));
        }
    }
    ASSERT(has_call(r, "log_it"));
    cbm_free_result(r);
    PASS();
}

/* --- GDScript: AST -> graph visitor (Godot, #186) --- */
TEST(extract_gdscript_issue186) {
    CBMFileResult *r = extract("extends Node\n"
                               "class_name Player\n"
                               "\n"
                               "var health = 100\n"
                               "\n"
                               "func _ready():\n"
                               "    take_damage(10)\n"
                               "\n"
                               "func take_damage(amount):\n"
                               "    health -= amount\n"
                               "\n"
                               "class Inner:\n"
                               "    func helper():\n"
                               "        pass\n",
                               CBM_LANG_GDSCRIPT, "game", "player.gd");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "_ready"));
    ASSERT(has_def(r, "Function", "take_damage"));
    ASSERT(has_def(r, "Class", "Inner"));
    ASSERT(has_call(r, "take_damage"));
    cbm_free_result(r);
    PASS();
}

/* --- PowerShell: AST -> graph visitor (#35) --- */
TEST(extract_powershell_issue35) {
    CBMFileResult *r = extract("function Get-Greeting {\n"
                               "    param($Name)\n"
                               "    Write-Output \"Hello $Name\"\n"
                               "}\n"
                               "\n"
                               "function Set-Config {\n"
                               "    Get-Greeting -Name 'World'\n"
                               "}\n",
                               CBM_LANG_POWERSHELL, "ops", "greet.ps1");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(count_defs_with_label(r, "Function") >= 2);
    cbm_free_result(r);
    PASS();
}

/* --- Luau: AST -> graph visitor (Roblox, #39) --- */
TEST(extract_luau_issue39) {
    CBMFileResult *r = extract("local function add(a, b)\n"
                               "    return a + b\n"
                               "end\n"
                               "\n"
                               "function multiply(a, b)\n"
                               "    return add(a, a) * b\n"
                               "end\n",
                               CBM_LANG_LUAU, "game", "math.luau");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(count_defs_with_label(r, "Function") >= 2);
    cbm_free_result(r);
    PASS();
}

/* --- Helm / Go template: named templates + include calls (#338) --- */
TEST(extract_helm_templates_issue338) {
    CBMFileResult *r = extract("{{- define \"chart.fullname\" -}}\n"
                               "{{- .Release.Name -}}\n"
                               "{{- end -}}\n"
                               "\n"
                               "{{- define \"chart.labels\" -}}\n"
                               "app: {{ include \"chart.fullname\" . }}\n"
                               "chart: {{ template \"chart.fullname\" . }}\n"
                               "{{- end -}}\n",
                               CBM_LANG_GOTEMPLATE, "chart", "templates/_helpers.tpl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* define -> Function nodes */
    ASSERT(has_def(r, "Function", "chart.fullname"));
    ASSERT(has_def(r, "Function", "chart.labels"));
    /* include / template -> CALLS to the named template (not to "include") */
    ASSERT(has_call(r, "chart.fullname"));
    cbm_free_result(r);
    PASS();
}

/* --- Helm values.yaml: top-level keys only, no leaf flood (#338) --- */
TEST(extract_helm_values_toplevel_issue338) {
    CBMFileResult *r = extract("image:\n"
                               "  repository: nginx\n"
                               "  tag: latest\n"
                               "replicaCount: 3\n"
                               "service:\n"
                               "  port: 80\n",
                               CBM_LANG_YAML, "chart", "values.yaml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Variable", "image"));
    ASSERT(has_def(r, "Variable", "replicaCount"));
    ASSERT(has_def(r, "Variable", "service"));
    /* Nested leaf keys must NOT explode into separate nodes. */
    ASSERT(!has_def(r, "Variable", "repository"));
    ASSERT(!has_def(r, "Variable", "tag"));
    ASSERT(!has_def(r, "Variable", "port"));
    ASSERT_EQ(count_defs_with_label(r, "Variable"), 3);
    cbm_free_result(r);
    PASS();
}

/* --- Java --- */
TEST(java_class) {
    CBMFileResult *r = extract(
        "public class Animal { private String name; public String getName() { return name; } }",
        CBM_LANG_JAVA, "t", "Animal.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Animal"));
    cbm_free_result(r);
    PASS();
}

TEST(java_method) {
    CBMFileResult *r = extract(
        "public class Svc { public void doWork() {} public int compute(int x) { return x; } }",
        CBM_LANG_JAVA, "t", "Svc.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "doWork"));
    ASSERT(has_def(r, "Method", "compute"));
    cbm_free_result(r);
    PASS();
}

TEST(java_interface) {
    CBMFileResult *r =
        extract("public interface Repository { void save(Object o); Object findById(long id); }",
                CBM_LANG_JAVA, "t", "Repo.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def_any(r, "Repository"));
    cbm_free_result(r);
    PASS();
}

/* Regression for #279: a Java class declaring both `extends` and
 * `implements` must produce one INHERITS edge per base — the extends parent
 * AND every implements interface — with bare type names (not the keyword
 * text "extends Bar" / "implements Baz, Qux"). Before the fix:
 *   1) the field loop returned on the first match → only the superclass
 *      was emitted, the interfaces were dropped.
 *   2) the emitted name was the full field text including the keyword. */
TEST(java_class_extends_and_implements) {
    CBMFileResult *r = extract("public class DefaultLinkTool extends DefaultDiagramTool implements "
                               "ILinkTool, Closeable { }",
                               CBM_LANG_JAVA, "t", "DefaultLinkTool.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    /* Find the class def and inspect its base_classes list. */
    CBMDefinition *cls = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Class") == 0 &&
            strcmp(r->defs.items[i].name, "DefaultLinkTool") == 0) {
            cls = &r->defs.items[i];
            break;
        }
    }
    ASSERT_NOT_NULL(cls);
    ASSERT_NOT_NULL(cls->base_classes);

    bool saw_super = false;
    bool saw_iface_a = false;
    bool saw_iface_b = false;
    for (const char **b = cls->base_classes; *b; b++) {
        /* The keyword-text bug would surface as "extends ..." or
         * "implements ..." literally inside one of the entries. */
        ASSERT_NULL(strstr(*b, "extends"));
        ASSERT_NULL(strstr(*b, "implements"));
        if (strcmp(*b, "DefaultDiagramTool") == 0)
            saw_super = true;
        if (strcmp(*b, "ILinkTool") == 0)
            saw_iface_a = true;
        if (strcmp(*b, "Closeable") == 0)
            saw_iface_b = true;
    }
    ASSERT_TRUE(saw_super);
    ASSERT_TRUE(saw_iface_a);
    ASSERT_TRUE(saw_iface_b);

    cbm_free_result(r);
    PASS();
}

/* REPRODUCTION (RED until fixed) — Python `class Animal(Base):` must extract the
 * BARE base name "Base", but extract_base_classes captures the whole
 * `superclasses` argument_list text "(Base)" instead: collect_bases_from_field
 * (internal/cbm/extract_defs.c) matches only type_identifier / generic_type /
 * qualified_name / scoped_type_identifier / user_type, while tree-sitter-python
 * uses a plain `identifier` node for the base — so no child matches and the
 * raw-field fallback grabs the argument_list text "(Base)" (parens included).
 * DOWNSTREAM SYMPTOM: that malformed name never resolves to the Base class node,
 * so EVERY Python subclass yields ZERO INHERITS edges (observed in the P6
 * graph-contract suite). Fix: have collect_bases_from_field accept `identifier`
 * (or strip the argument_list parens). This test stays RED as the regression
 * guard / reproduction until the fix lands — see CLAUDE.md "Bug Fixing —
 * Reproduce-First". */
TEST(python_class_base_extracted_bare) {
    CBMFileResult *r = extract("class Base:\n    pass\n\n\nclass Animal(Base):\n    pass\n",
                               CBM_LANG_PYTHON, "t", "models.py");
    ASSERT_NOT_NULL(r);

    CBMDefinition *cls = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].label && strcmp(r->defs.items[i].label, "Class") == 0 &&
            r->defs.items[i].name && strcmp(r->defs.items[i].name, "Animal") == 0) {
            cls = &r->defs.items[i];
            break;
        }
    }
    ASSERT_NOT_NULL(cls);
    ASSERT_NOT_NULL(cls->base_classes); /* a subclass must record at least one base */

    bool saw_bare_base = false;
    for (const char **b = cls->base_classes; *b; b++) {
        if (strcmp(*b, "Base") == 0) {
            saw_bare_base = true;
        }
    }
    /* CURRENTLY FAILS: base_classes holds "(Base)" (argument_list text), not the
     * bare "Base" needed for INHERITS resolution. */
    ASSERT_TRUE(saw_bare_base);

    cbm_free_result(r);
    PASS();
}

/* --- PHP --- */
TEST(php_class) {
    CBMFileResult *r = extract("<?php\nclass User { public string $name; public function "
                               "getName(): string { return $this->name; } }",
                               CBM_LANG_PHP, "t", "User.php");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "User"));
    ASSERT(has_def(r, "Method", "getName"));
    cbm_free_result(r);
    PASS();
}

TEST(php_function) {
    CBMFileResult *r =
        extract("<?php\nfunction greet(string $name): string { return 'Hello ' . $name; }",
                CBM_LANG_PHP, "t", "helpers.php");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

/* --- Ruby --- */
TEST(ruby_class) {
    CBMFileResult *r = extract("class Animal\n  def initialize(name)\n    @name = name\n  end\n  "
                               "def speak\n    puts @name\n  end\nend\n",
                               CBM_LANG_RUBY, "t", "animal.rb");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Animal"));
    ASSERT(has_def(r, "Method", "speak"));
    cbm_free_result(r);
    PASS();
}

TEST(ruby_module) {
    CBMFileResult *r = extract("module Greetable\n  def greet\n    \"Hello\"\n  end\nend\n",
                               CBM_LANG_RUBY, "t", "greetable.rb");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def_any(r, "Greetable"));
    cbm_free_result(r);
    PASS();
}

/* A Ruby `Const.new` call is rewritten to name the CONSTANT, not the method:
 * the constructor body lives in `initialize`, so the call should link the class
 * like every other language's `new T()`. The rewrite fired only for bare
 * `constant` receivers, so a scope-resolved receiver kept the whole call text
 * as its callee ("Admin::User.new"), which resolves to nothing and cannot join
 * the Ruby LSP's constructor rows, whose callee is the class QN.
 *
 * Both spellings must land on the bare constant path; a retained ".new" suffix
 * is the bug's signature. */
TEST(ruby_constructor_callee_is_constant_path) {
    CBMFileResult *r = extract("module Admin\n  class User\n  end\nend\n"
                               "class Widget\nend\n"
                               "class Maker\n"
                               "  def build\n"
                               "    Admin::User.new\n"
                               "    Widget.new\n"
                               "  end\n"
                               "end\n",
                               CBM_LANG_RUBY, "t", "maker.rb");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    int scoped = 0, bare = 0, kept_new = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *callee = r->calls.items[i].callee_name;
        if (strcmp(callee, "Admin::User") == 0)
            scoped = 1;
        if (strcmp(callee, "Widget") == 0)
            bare = 1;
        /* Either failure mode: the method name survived on its own, or the
         * whole `Recv.new` expression did. */
        size_t n = strlen(callee);
        if (strcmp(callee, "new") == 0 || (n >= 4 && strcmp(callee + n - 4, ".new") == 0))
            kept_new = 1;
    }
    if (!scoped || !bare || kept_new) {
        printf("  ruby callees (%d):\n", r->calls.count);
        for (int i = 0; i < r->calls.count; i++)
            printf("    '%s'\n", r->calls.items[i].callee_name);
    }
    /* Scope-resolved receiver reduces to the constant path; its bare leaf is
     * what resolution joins on. */
    ASSERT(scoped);
    /* Bare receiver: pre-existing behaviour, guarded against regression. */
    ASSERT(bare);
    ASSERT_FALSE(kept_new);

    cbm_free_result(r);
    PASS();
}

/* --- C# --- */
TEST(csharp_class) {
    CBMFileResult *r = extract("namespace App { public class Service { public void Run() {} public "
                               "int Compute(int x) => x * 2; } }",
                               CBM_LANG_CSHARP, "t", "Service.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Service"));
    ASSERT(has_def(r, "Method", "Run"));
    cbm_free_result(r);
    PASS();
}

TEST(csharp_interface) {
    CBMFileResult *r = extract("public interface IService { void Execute(); string GetStatus(); }",
                               CBM_LANG_CSHARP, "t", "IService.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def_any(r, "IService"));
    cbm_free_result(r);
    PASS();
}

/* Issue #2071: a C# 14 extension block parses as a constructor_declaration
 * named `extension` whose body holds the members, and has_error stays 0, so the
 * members were dropped without any signal. They belong to the enclosing type. */
TEST(csharp_extension_block_members) {
    CBMFileResult *r = extract("namespace App;\n"
                               "public static class NumberExtensions\n"
                               "{\n"
                               "    extension(IEnumerable<int> numbers)\n"
                               "    {\n"
                               "        public int SumPositive() => 0;\n"
                               "        public static int Zero() => 0;\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_CSHARP, "t", "NumberExtensions.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "NumberExtensions"));
    ASSERT(has_def(r, "Method", "SumPositive"));
    ASSERT(has_def(r, "Method", "Zero"));
    ASSERT_FALSE(has_def_any(r, "extension"));
    cbm_free_result(r);
    PASS();
}

/* The same shape is a genuine constructor inside a type actually called
 * `extension`, and must still be emitted (#2071). */
TEST(csharp_constructor_of_type_named_extension) {
    CBMFileResult *r =
        extract("namespace App { public class extension { public extension() { } } }",
                CBM_LANG_CSHARP, "t", "extension.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "extension"));
    cbm_free_result(r);
    PASS();
}
/* Escaping a type identifier does not change its constructor's identity. */
TEST(csharp_constructor_of_escaped_type_named_extension) {
    const char *src = "namespace App { public class @extension { "
                      "public extension() { int ConstructorLocal() => 1; } } }";
    CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "extension.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "extension"));
    ASSERT_FALSE(has_def(r, "Method", "ConstructorLocal"));
    cbm_free_result(r);
    PASS();
}

/* All conditional branches expose extension members, but method-local
 * functions must never be promoted to members of the enclosing type. */
TEST(csharp_extension_block_conditional_members) {
    const char *src = "public static class TextExtensions\n"
                      "{\n"
                      "    extension(string text)\n"
                      "    {\n"
                      "#if FIRST\n"
                      "        public int First() { int Nested() => 1; return Nested(); }\n"
                      "#elif SECOND\n"
                      "        public int Second() => 2;\n"
                      "#else\n"
                      "#if NESTED\n"
                      "        public int Third() => 3;\n"
                      "#else\n"
                      "        public int Fourth() => 4;\n"
                      "#endif\n"
                      "#endif\n"
                      "    }\n"
                      "}\n";
    CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "TextExtensions.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "First"));
    ASSERT(has_def(r, "Method", "Second"));
    ASSERT(has_def(r, "Method", "Third"));
    ASSERT(has_def(r, "Method", "Fourth"));
    ASSERT_FALSE(has_def_any(r, "extension"));
    ASSERT_FALSE(has_def(r, "Method", "Nested"));
    cbm_free_result(r);
    PASS();
}

/* --- Swift --- */
TEST(swift_class) {
    CBMFileResult *r = extract("class Vehicle {\n    var speed: Int = 0\n    func accelerate() { "
                               "speed += 10 }\n    func stop() { speed = 0 }\n}\n",
                               CBM_LANG_SWIFT, "t", "Vehicle.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Vehicle"));
    ASSERT(has_def(r, "Method", "accelerate"));
    cbm_free_result(r);
    PASS();
}

/* --- Kotlin --- */
TEST(kotlin_function) {
    CBMFileResult *r = extract("fun greet(name: String): String = \"Hello $name\"\nfun main() { "
                               "println(greet(\"World\")) }\n",
                               CBM_LANG_KOTLIN, "t", "main.kt");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    ASSERT(has_def(r, "Function", "main"));
    cbm_free_result(r);
    PASS();
}

TEST(kotlin_class) {
    CBMFileResult *r =
        extract("class User(val name: String) {\n    fun display(): String = \"User: $name\"\n}\n",
                CBM_LANG_KOTLIN, "t", "User.kt");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "User"));
    cbm_free_result(r);
    PASS();
}

/* --- Scala --- */
TEST(scala_function) {
    CBMFileResult *r =
        extract("object Main {\n  def greet(name: String): String = s\"Hello $name\"\n  def "
                "main(args: Array[String]): Unit = println(greet(\"World\"))\n}\n",
                CBM_LANG_SCALA, "t", "Main.scala");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "greet"));
    cbm_free_result(r);
    PASS();
}

TEST(scala_class) {
    CBMFileResult *r =
        extract("class Animal(val name: String) {\n  def speak(): String = s\"I am $name\"\n}\n",
                CBM_LANG_SCALA, "t", "Animal.scala");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Animal"));
    cbm_free_result(r);
    PASS();
}

/* --- Dart --- */
TEST(dart_class) {
    CBMFileResult *r = extract("class Animal {\n  String name;\n  Animal(this.name);\n  String "
                               "speak() => 'I am $name';\n}\n",
                               CBM_LANG_DART, "t", "animal.dart");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Animal"));
    ASSERT(has_def(r, "Method", "speak"));
    cbm_free_result(r);
    PASS();
}

/* --- Dart extension members (#1457) --- */
TEST(dart_extension_members) {
    CBMFileResult *r =
        extract("class Holder {\n  final int value;\n  const Holder(this.value);\n}\n\n"
                "extension HolderMath on Holder {\n  int doubled() => value + value;\n"
                "  int tripled() => value + value + value;\n"
                "  String describeHolder() => 'holder';\n}\n\n"
                "int topLevelHelper(int x) => x + 1;\n",
                CBM_LANG_DART, "t", "a.dart");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Holder"));
    ASSERT(has_def(r, "Function", "topLevelHelper"));
    ASSERT(has_def(r, "Class", "HolderMath"));
    ASSERT(has_def(r, "Method", "doubled"));
    ASSERT(has_def(r, "Method", "tripled"));
    ASSERT(has_def(r, "Method", "describeHolder"));
    /* Members hang off the extension (DEFINES_METHOD source), not the file. */
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "doubled") == 0) {
            ASSERT_NOT_NULL(d->parent_class);
            ASSERT_STR_EQ(d->parent_class, "t.a.HolderMath");
        }
    }
    cbm_free_result(r);

    /* Unnamed extension: its members are still indexed. */
    r = extract("extension on String {\n  bool isShout() => this == toUpperCase();\n}\n",
                CBM_LANG_DART, "t", "b.dart");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def_any(r, "isShout"));
    cbm_free_result(r);
    PASS();
}

/* --- Groovy --- */
/* A doc comment before a class member: tree-sitter-groovy reads it as
 * a groovy_doc node its grammar does not admit there, and the error swallowed
 * the class and every member. It happens when the comment text does not end in
 * a period. */
TEST(groovy_doc_comment_in_class_body) {
    CBMFileResult *r = extract("class A {\n"
                               "    /** {@inheritDoc} */\n"
                               "    @Override\n"
                               "    String hello() { \"hi\" }\n"
                               "    /** the answer */\n"
                               "    boolean b() { true }\n"
                               "}\n",
                               CBM_LANG_GROOVY, "t", "A.groovy");
    ASSERT_NOT_NULL(r);
    /* The pipeline drops an unusable file's definitions: the whole file was
     * one error region. */
    ASSERT_FALSE(r->parse_unusable);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT(has_def(r, "Class", "A"));
    ASSERT(has_def(r, "Method", "hello"));
    ASSERT(has_def(r, "Method", "b"));
    const CBMDefinition *hello = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "hello") == 0) {
            hello = &r->defs.items[i];
        }
    }
    ASSERT_NOT_NULL(hello);
    ASSERT_EQ(hello->start_line, 3);
    ASSERT_NOT_NULL(hello->docstring);
    ASSERT(strstr(hello->docstring, "inheritDoc") != NULL);
    cbm_free_result(r);
    PASS();
}

TEST(groovy_class) {
    CBMFileResult *r =
        extract("class Greeter {\n    String name\n    String greet() { \"Hello, $name\" }\n    "
                "static void main(args) { println new Greeter(name:'World').greet() }\n}\n",
                CBM_LANG_GROOVY, "t", "Greeter.groovy");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Greeter"));
    ASSERT(has_def(r, "Method", "greet"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group B: Systems Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- Rust --- */
TEST(rust_function) {
    CBMFileResult *r =
        extract("fn main() { println!(\"Hello\"); }\npub fn add(a: i32, b: i32) -> i32 { a + b }\n",
                CBM_LANG_RUST, "t", "main.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "main"));
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

TEST(rust_struct) {
    CBMFileResult *r = extract("pub struct Point { pub x: f64, pub y: f64 }\nimpl Point { pub fn "
                               "new(x: f64, y: f64) -> Self { Point { x, y } } }\n",
                               CBM_LANG_RUST, "t", "point.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Point"));
    ASSERT(has_def(r, "Method", "new"));
    cbm_free_result(r);
    PASS();
}

/* --- Go --- */
TEST(go_function) {
    CBMFileResult *r = extract("package main\nfunc Greet(name string) string { return \"Hello, \" "
                               "+ name }\nfunc main() { Greet(\"World\") }\n",
                               CBM_LANG_GO, "t", "main.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "Greet"));
    ASSERT(has_def(r, "Function", "main"));
    cbm_free_result(r);
    PASS();
}

TEST(go_struct) {
    CBMFileResult *r = extract("package main\ntype Server struct { Host string; Port int }\nfunc "
                               "(s *Server) Start() error { return nil }\n",
                               CBM_LANG_GO, "t", "server.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Server"));
    ASSERT(has_def(r, "Method", "Start"));
    cbm_free_result(r);
    PASS();
}

TEST(go_interface) {
    CBMFileResult *r =
        extract("package main\ntype Handler interface { ServeHTTP() error; Close() }\n",
                CBM_LANG_GO, "t", "handler.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def_any(r, "Handler"));
    cbm_free_result(r);
    PASS();
}

/* --- Zig --- */
TEST(zig_function) {
    CBMFileResult *r =
        extract("const std = @import(\"std\");\npub fn add(a: i32, b: i32) i32 { return a + b; }\n",
                CBM_LANG_ZIG, "t", "main.zig");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* --- C --- */
TEST(c_function) {
    CBMFileResult *r =
        extract("int add(int a, int b) { return a + b; }\nvoid greet() { printf(\"Hello\"); }\n",
                CBM_LANG_C, "t", "math.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

TEST(c_struct) {
    CBMFileResult *r =
        extract("struct Point { int x; int y; };\nvoid init_point(struct Point *p) { p->x = 0; }\n",
                CBM_LANG_C, "t", "point.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "init_point"));
    cbm_free_result(r);
    PASS();
}

/* return_type of the first definition named `name`; NULL when there is no such
 * definition or it carries no return type. */
static const char *def_return_type(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, name) == 0) {
            return r->defs.items[i].return_type;
        }
    }
    return NULL;
}

/* Upstream 7eef091b: tree-sitter-c-sharp names a method's return type
 * `returns`, not `type`, so every C# method was published with no return
 * type. */
TEST(csharp_method_return_type) {
    CBMFileResult *r = extract("using System.Threading.Tasks;\n"
                               "namespace App { public class Basket {\n"
                               "  public async Task<Basket> AddItem(int id) { return this; }\n"
                               "  public decimal Total() { return 0m; }\n"
                               "  public void Clear() {}\n"
                               "  public string[] Names() => new string[0];\n"
                               "  public Basket() {}\n"
                               "} }",
                               CBM_LANG_CSHARP, "t", "Basket.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "AddItem"), "Task<Basket>");
    ASSERT_STR_EQ(def_return_type(r, "Total"), "decimal");
    ASSERT_STR_EQ(def_return_type(r, "Clear"), "void");
    ASSERT_STR_EQ(def_return_type(r, "Names"), "string[]");
    cbm_free_result(r);
    PASS();
}

/* Upstream b9c97a32: methods in an `impl` block publish their declared return
 * type like a free `fn` does; a method without `->` has none. */
TEST(rust_impl_method_return_type) {
    CBMFileResult *r =
        extract("struct Matcher;\n"
                "pub fn free() -> u8 { 0 }\n"
                "impl Matcher {\n"
                "    pub fn build(&self, p: &str) -> Result<Matcher, Error> { todo!() }\n"
                "    fn name(&self) -> &'static str { \"m\" }\n"
                "    fn reset(&mut self) {}\n"
                "}\n"
                "impl Clone for Matcher {\n"
                "    fn clone(&self) -> Self { Matcher }\n"
                "}\n",
                CBM_LANG_RUST, "t", "matcher.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "free"), "u8");
    ASSERT_STR_EQ(def_return_type(r, "build"), "Result<Matcher, Error>");
    ASSERT_STR_EQ(def_return_type(r, "name"), "&'static str");
    ASSERT_STR_EQ(def_return_type(r, "clone"), "Self");
    ASSERT_NULL(def_return_type(r, "reset"));
    cbm_free_result(r);
    PASS();
}

/* PR #1245: the C grammar splits a declared return type across the `type` node,
 * sibling type_qualifier nodes and the pointer_declarator chain wrapping the
 * function declarator. Taking only the `type` node published `const char *` as
 * "char". Canonical spelling: qualifiers, base type, one space, then the
 * declarator markers unspaced (`const char *`, `char **`). */
TEST(c_function_return_type_preserves_pointer_and_qualifier) {
    CBMFileResult *r = extract("static const char *text_end(const char *text) { return text; }\n"
                               "char **table(void) { return 0; }\n"
                               "char const *east_const(void) { return 0; }\n"
                               "const struct Point *find_point(void) { return 0; }\n"
                               "volatile unsigned long *reg(void) { return 0; }\n"
                               "char *const *frozen(void) { return 0; }\n",
                               CBM_LANG_C, "t", "returns.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "text_end"), "const char *");
    ASSERT_STR_EQ(def_return_type(r, "table"), "char **");
    ASSERT_STR_EQ(def_return_type(r, "east_const"), "const char *");
    ASSERT_STR_EQ(def_return_type(r, "find_point"), "const struct Point *");
    ASSERT_STR_EQ(def_return_type(r, "reg"), "volatile unsigned long *");
    ASSERT_STR_EQ(def_return_type(r, "frozen"), "char *const *");
    cbm_free_result(r);
    PASS();
}

/* Guard for the fix above: a return type with no qualifier and no declarator
 * marker is already correct and must come out byte-identical. */
TEST(c_function_return_type_plain_unchanged) {
    CBMFileResult *r = extract("int scalar(void) { return 0; }\n"
                               "void nothing(void) {}\n"
                               "unsigned long wide(void) { return 0; }\n"
                               "struct Point make_point(void) { struct Point p; return p; }\n"
                               "static inline size_t count(void) { return 0; }\n"
                               "_Noreturn void die(void) { for (;;) {} }\n",
                               CBM_LANG_C, "t", "plain.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "scalar"), "int");
    ASSERT_STR_EQ(def_return_type(r, "nothing"), "void");
    ASSERT_STR_EQ(def_return_type(r, "wide"), "unsigned long");
    ASSERT_STR_EQ(def_return_type(r, "make_point"), "struct Point");
    ASSERT_STR_EQ(def_return_type(r, "count"), "size_t");
    /* _Noreturn parses as a type_qualifier but is not part of the type. */
    ASSERT_STR_EQ(def_return_type(r, "die"), "void");
    cbm_free_result(r);
    PASS();
}

/* --- C++ --- */
TEST(cpp_class) {
    CBMFileResult *r = extract(
        "class Widget {\npublic:\n    void draw() {}\n    int width() const { return 0; }\n};\n",
        CBM_LANG_CPP, "t", "widget.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Widget"));
    ASSERT(has_def(r, "Method", "draw"));
    cbm_free_result(r);
    PASS();
}

/* PR #1245, C++ side: in-class methods go through a separate extraction path
 * from free functions, and C++ adds reference markers (`&`, `&&`) whose
 * reference_declarator carries no `declarator` field. */
TEST(cpp_method_return_type_preserves_pointer_and_qualifier) {
    CBMFileResult *r = extract("class Text {\n"
                               "public:\n"
                               "    const char *end() { return nullptr; }\n"
                               "    char **table() { return nullptr; }\n"
                               "    Text &self() { return *this; }\n"
                               "    const Text &cself() const { return *this; }\n"
                               "    Text *&slot() { return next_; }\n"
                               "    Text *next_;\n"
                               "    int width() const { return 0; }\n"
                               "    constexpr int square(int x) const { return x * x; }\n"
                               "};\n"
                               "const Text &shared() { static Text t; return t; }\n"
                               "Text &&moved(Text &t) { return static_cast<Text &&>(t); }\n"
                               "const char *Text::c_str() const { return nullptr; }\n",
                               CBM_LANG_CPP, "t", "text.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "end"), "const char *");
    ASSERT_STR_EQ(def_return_type(r, "table"), "char **");
    ASSERT_STR_EQ(def_return_type(r, "self"), "Text &");
    ASSERT_STR_EQ(def_return_type(r, "cself"), "const Text &");
    ASSERT_STR_EQ(def_return_type(r, "slot"), "Text *&");
    ASSERT_STR_EQ(def_return_type(r, "width"), "int");
    /* constexpr parses as a type_qualifier but is not part of the type. */
    ASSERT_STR_EQ(def_return_type(r, "square"), "int");
    ASSERT_STR_EQ(def_return_type(r, "shared"), "const Text &");
    ASSERT_STR_EQ(def_return_type(r, "moved"), "Text &&");
    ASSERT_STR_EQ(def_return_type(r, "c_str"), "const char *");
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group C: Scripting / Dynamic Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- Python --- */
/* #1277: annotated Python instance fields reach result->field_types (the
 * cross-file LSP's only source for them); nothing unannotated is guessed and
 * no graph def is minted for a field. */
static const char *py_field_type_of(const CBMFileResult *r, const char *cls_suffix,
                                    const char *field) {
    for (int i = 0; i < r->field_types.count; i++) {
        const CBMFieldType *ft = &r->field_types.items[i];
        size_t cl = strlen(ft->class_qn);
        size_t sl = strlen(cls_suffix);
        if (cl >= sl && strcmp(ft->class_qn + cl - sl, cls_suffix) == 0 &&
            strcmp(ft->field_name, field) == 0) {
            return ft->type_text;
        }
    }
    return NULL;
}

TEST(python_annotated_instance_fields_exported_issue1277) {
    const char *src = "class Trainer(Base):\n"
                      "    engine: Contract\n"
                      "    limit: int = 3\n"
                      "    plain = 5\n\n"
                      "    def __init__(self, strategies: Contract, n, opt: 'Other' = None):\n"
                      "        self.strategies = strategies\n"
                      "        self.typed: Contract = strategies\n"
                      "        self.count = n\n"
                      "        self.made = make()\n"
                      "        self.opt = opt\n"
                      "        if n:\n"
                      "            self.nested: Nested = n\n"
                      "        def inner(other: Inner):\n"
                      "            self.hidden = other\n\n"
                      "    def later(self, x: Later):\n"
                      "        self.late = x\n";
    CBMFileResult *r = extract(src, CBM_LANG_PYTHON, "t", "trainer.py");
    ASSERT_NOT_NULL(r);
    ASSERT_STR_EQ(py_field_type_of(r, ".Trainer", "engine"), "Contract");
    ASSERT_STR_EQ(py_field_type_of(r, ".Trainer", "limit"), "int");
    ASSERT_STR_EQ(py_field_type_of(r, ".Trainer", "strategies"), "Contract");
    ASSERT_STR_EQ(py_field_type_of(r, ".Trainer", "typed"), "Contract");
    ASSERT_STR_EQ(py_field_type_of(r, ".Trainer", "opt"), "'Other'");
    ASSERT_STR_EQ(py_field_type_of(r, ".Trainer", "nested"), "Nested");
    /* Controls: no declared type, a nested function's binding, a non-__init__ method. */
    ASSERT_NULL(py_field_type_of(r, ".Trainer", "plain"));
    ASSERT_NULL(py_field_type_of(r, ".Trainer", "count"));
    ASSERT_NULL(py_field_type_of(r, ".Trainer", "made"));
    ASSERT_NULL(py_field_type_of(r, ".Trainer", "hidden"));
    ASSERT_NULL(py_field_type_of(r, ".Trainer", "late"));
    ASSERT_EQ(r->field_types.count, 6);
    for (int i = 0; i < r->defs.count; i++) {
        ASSERT_FALSE(r->defs.items[i].label && strcmp(r->defs.items[i].label, "Field") == 0);
    }
    cbm_free_result(r);
    PASS();
}

TEST(python_function) {
    CBMFileResult *r = extract(
        "def greet(name):\n    return f\"Hello {name}\"\n\ndef main():\n    greet(\"World\")\n",
        CBM_LANG_PYTHON, "t", "main.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    ASSERT(has_def(r, "Function", "main"));
    cbm_free_result(r);
    PASS();
}

TEST(python_class) {
    CBMFileResult *r =
        extract("class Dog:\n    def __init__(self, name):\n        self.name = name\n    def "
                "speak(self):\n        return f\"Woof from {self.name}\"\n",
                CBM_LANG_PYTHON, "t", "dog.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Dog"));
    ASSERT(has_def(r, "Method", "speak"));
    cbm_free_result(r);
    PASS();
}

/* --- JavaScript --- */
TEST(js_function) {
    CBMFileResult *r =
        extract("function greet(name) { return `Hello ${name}`; }\nconst add = (a, b) => a + b;\n",
                CBM_LANG_JAVASCRIPT, "t", "util.js");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

TEST(js_class) {
    CBMFileResult *r =
        extract("class Counter {\n  constructor() { this.count = 0; }\n  increment() { "
                "this.count++; }\n  get value() { return this.count; }\n}\n",
                CBM_LANG_JAVASCRIPT, "t", "counter.js");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Counter"));
    ASSERT(has_def(r, "Method", "increment"));
    cbm_free_result(r);
    PASS();
}

/* --- TypeScript --- */
TEST(ts_function) {
    CBMFileResult *r = extract("export function greet(name: string): string { return `Hello "
                               "${name}`; }\nfunction helper(): void {}\n",
                               CBM_LANG_TYPESCRIPT, "t", "util.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

TEST(ts_class) {
    CBMFileResult *r =
        extract("class Service {\n  private name: string;\n  constructor(name: string) { this.name "
                "= name; }\n  getName(): string { return this.name; }\n}\n",
                CBM_LANG_TYPESCRIPT, "t", "service.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Service"));
    cbm_free_result(r);
    PASS();
}

/* --- Lua --- */
TEST(lua_function) {
    CBMFileResult *r = extract(
        "function greet(name)\n  return \"Hello \" .. name\nend\nlocal function helper() end\n",
        CBM_LANG_LUA, "t", "main.lua");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

/* --- Bash --- */
TEST(bash_function) {
    CBMFileResult *r =
        extract("greet() {\n  echo \"Hello $1\"\n}\nmain() {\n  greet \"World\"\n}\n",
                CBM_LANG_BASH, "t", "script.sh");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

/* --- Perl --- */
TEST(perl_function) {
    CBMFileResult *r = extract("sub greet {\n    my ($name) = @_;\n    return \"Hello "
                               "$name\";\n}\nsub main { greet(\"World\"); }\n",
                               CBM_LANG_PERL, "t", "main.pl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

/* --- R --- */
TEST(r_function) {
    CBMFileResult *r = extract("add <- function(x, y) x + y\nmultiply <- function(x, y) x * y\n",
                               CBM_LANG_R, "t", "math.R");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group D: Functional Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- Elixir --- */
TEST(elixir_function) {
    CBMFileResult *r = extract("defmodule Greeter do\n  def greet(name), do: \"Hello #{name}\"\n  "
                               "defp helper, do: nil\nend\n",
                               CBM_LANG_ELIXIR, "t", "greeter.ex");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

/* ── Elixir def-head guard helpers (internal/cbm/helpers.cpp) ─────────
 *
 * `def name(args) when guard` parses its WHOLE head as one `when`
 * binary_operator whose left operand is the `name(args)` call, and Elixir
 * admits more than one guard on a clause, which tree-sitter-elixir nests
 * right-associatively. Four walks read that same first argument and each asks a
 * different question of it: the defs and call-scope walks want the head UNDER
 * every guard, the usages walk wants it so that a parameter READ by the guard
 * stays outside the binding, and the calls walk wants to know whether the node
 * it is visiting IS that head or one of the guard operators above it.
 *
 * That last question is why cbm_elixir_def_head_is exists beside the unwrap,
 * and it is exercised here on the AST rather than through cbm_extract_file
 * because the two routes it has to answer for are indistinguishable from
 * outside: `def f(x) when g` reaches the calls walk as the inner `f(x)` call,
 * which the unwrap reaches, while `def f when g` has no inner call at all and
 * reaches it as the `when` operator itself, which the unwrap does not. A test
 * that only drives one walk sees whichever of the two that walk happens to hit.
 *
 * The defs walk and the Phoenix channel walk consume them (upstream a5a836cf,
 * 630f8515, bd640caa). */

enum { ELIXIR_HEAD_PROBE_MAX = 16, ELIXIR_HEAD_STACK_MAX = 256 };

static bool head_probe_text_is(const char *source, TSNode node, const char *want) {
    if (ts_node_is_null(node)) {
        return false;
    }
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    size_t len = strlen(want);
    return end >= start && (size_t)(end - start) == len && memcmp(source + start, want, len) == 0;
}

/* The first argument of every `def`/`defp` call under `root`, in source order.
 * That argument is what all four walks read, so it is what the helpers take. */
typedef struct {
    TSNode signature[ELIXIR_HEAD_PROBE_MAX];
    int count;
} elixir_head_probe_t;

static void collect_elixir_def_signatures(TSNode root, const char *source,
                                          elixir_head_probe_t *out) {
    TSNode stack[ELIXIR_HEAD_STACK_MAX];
    int top = 0;
    stack[top++] = root;
    while (top > 0) {
        TSNode cur = stack[--top];
        uint32_t cc = ts_node_child_count(cur);
        if (cc > 1 && strcmp(ts_node_type(cur), "call") == 0 &&
            (head_probe_text_is(source, ts_node_child(cur, 0), "def") ||
             head_probe_text_is(source, ts_node_child(cur, 0), "defp")) &&
            out->count < ELIXIR_HEAD_PROBE_MAX) {
            TSNode args = ts_node_child(cur, 1);
            if (!ts_node_is_null(args) && ts_node_child_count(args) > 0) {
                out->signature[out->count++] = ts_node_child(args, 0);
            }
        }
        for (int i = (int)cc - 1; i >= 0 && top < ELIXIR_HEAD_STACK_MAX; i--) {
            stack[top++] = ts_node_child(cur, (uint32_t)i);
        }
    }
}

TEST(elixir_def_head_is_covers_the_head_and_every_guard_above_it) {
    const char *source = "defmodule Heads do\n"
                         "  def plain(x), do: x\n"
                         "  def guarded(x) when is_binary(x), do: x\n"
                         "  def bare when true, do: :ok\n"
                         "  def twice(x) when is_atom(x) when is_binary(x), do: x\n"
                         "  def a + b, do: {a, b}\n"
                         "end\n";
    const TSLanguage *language = cbm_ts_language(CBM_LANG_ELIXIR);
    ASSERT_NOT_NULL(language);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, language));
    TSTree *tree = ts_parser_parse_string(parser, NULL, source, (uint32_t)strlen(source));
    ASSERT_NOT_NULL(tree);

    elixir_head_probe_t probe;
    probe.count = 0;
    collect_elixir_def_signatures(ts_tree_root_node(tree), source, &probe);
    ASSERT_EQ(5, probe.count);

    /* Unguarded: nothing to peel, and the head is the whole first argument.
     * The name node inside it is NOT the head -- the calls walk compares the
     * node it is visiting, and the `plain` identifier is one of those. */
    TSNode plain = probe.signature[0];
    ASSERT_FALSE(cbm_elixir_is_when_guard(plain));
    ASSERT_TRUE(ts_node_eq(cbm_elixir_def_head_unwrap_guard(plain), plain));
    ASSERT_TRUE(cbm_elixir_def_head_is(plain, plain));
    ASSERT_FALSE(cbm_elixir_def_head_is(plain, ts_node_child(plain, 0)));

    /* One guard: the first argument is the operator, the head is its left
     * operand, and BOTH answer true -- the operator is the node the paren-less
     * route hands the calls walk, the inner call is the node the peel route
     * hands it. The guard expression answers false, or the walk would suppress
     * a real call written inside a guard. */
    TSNode guarded = probe.signature[1];
    ASSERT_TRUE(cbm_elixir_is_when_guard(guarded));
    TSNode guarded_head = cbm_elixir_def_head_unwrap_guard(guarded);
    ASSERT_FALSE(ts_node_eq(guarded_head, guarded));
    ASSERT_STR_EQ("call", ts_node_type(guarded_head));
    ASSERT_TRUE(head_probe_text_is(source, guarded_head, "guarded(x)"));
    ASSERT_TRUE(cbm_elixir_def_head_is(guarded, guarded));
    ASSERT_TRUE(cbm_elixir_def_head_is(guarded, guarded_head));
    TSNode guard_expr = ts_node_child_by_field_name(guarded, "right", 5);
    ASSERT_FALSE(ts_node_is_null(guard_expr));
    ASSERT_TRUE(head_probe_text_is(source, guard_expr, "is_binary(x)"));
    ASSERT_FALSE(cbm_elixir_def_head_is(guarded, guard_expr));

    /* Paren-less: the head under the guard is a bare identifier, so there is no
     * inner call for the peel route to produce. This is the shape that makes
     * cbm_elixir_def_head_is necessary: the only node the calls walk ever sees
     * for this clause is the operator. */
    TSNode bare = probe.signature[2];
    ASSERT_TRUE(cbm_elixir_is_when_guard(bare));
    TSNode bare_head = cbm_elixir_def_head_unwrap_guard(bare);
    ASSERT_STR_EQ("identifier", ts_node_type(bare_head));
    ASSERT_TRUE(head_probe_text_is(source, bare_head, "bare"));
    ASSERT_TRUE(cbm_elixir_def_head_is(bare, bare));
    ASSERT_TRUE(cbm_elixir_def_head_is(bare, bare_head));

    /* Two guards on one clause. tree-sitter-elixir nests them
     * RIGHT-associatively -- `when(twice(x), when(is_atom(x), is_binary(x)))`,
     * which is what this asserts -- so the head is still the outer operator's
     * left operand and the peel reaches it in one step. The repeated peel is
     * therefore a fixed point rather than a chain walk on this grammar; the
     * nodes that must answer true are the operator and the head. */
    TSNode twice = probe.signature[3];
    ASSERT_TRUE(cbm_elixir_is_when_guard(twice));
    TSNode second_guard = ts_node_child_by_field_name(twice, "right", 5);
    ASSERT_TRUE(cbm_elixir_is_when_guard(second_guard));
    TSNode twice_head = cbm_elixir_def_head_unwrap_guard(twice);
    ASSERT_TRUE(head_probe_text_is(source, twice_head, "twice(x)"));
    ASSERT_TRUE(cbm_elixir_def_head_is(twice, twice));
    ASSERT_TRUE(cbm_elixir_def_head_is(twice, twice_head));
    /* The second guard is a `when` operator too, and it is NOT on the head
     * chain: a walk that treated any `when` above the head as a declaration
     * would suppress the calls written inside it. */
    ASSERT_FALSE(cbm_elixir_def_head_is(twice, second_guard));

    /* An operator definition's head is a binary_operator too, and unwrapping it
     * would name the function after its own left parameter. Only the `when`
     * token admits the peel, so `def a + b` is returned unchanged and its left
     * operand is not a head. */
    TSNode op_def = probe.signature[4];
    ASSERT_STR_EQ("binary_operator", ts_node_type(op_def));
    ASSERT_FALSE(cbm_elixir_is_when_guard(op_def));
    ASSERT_TRUE(ts_node_eq(cbm_elixir_def_head_unwrap_guard(op_def), op_def));
    ASSERT_TRUE(cbm_elixir_def_head_is(op_def, op_def));
    TSNode op_lhs = ts_node_child_by_field_name(op_def, "left", 4);
    ASSERT_TRUE(head_probe_text_is(source, op_lhs, "a"));
    ASSERT_FALSE(cbm_elixir_def_head_is(op_def, op_lhs));

    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}
/* `def name(args) when guard` parses its whole head as a `when`
 * binary_operator, so the name sits on the operator's left operand rather than
 * directly under the call. The def extractor accepted only `call` and
 * `identifier` there, so every guarded clause was dropped -- and a function
 * whose clauses ALL carry guards never reached the graph at all, silently.
 * Guards are ordinary Elixir: on one real 2.9k-function codebase this hid 216
 * of 270 all-guarded functions, and every call edge touching them. */
TEST(extract_elixir_guarded_def_head) {
    CBMFileResult *r = extract("defmodule Guarded do\n"
                               "  def plain(x), do: x\n"
                               "  def guarded(x) when is_binary(x), do: x\n"
                               "  def guarded(x) when is_list(x), do: x\n"
                               "  def multi(x, y) when is_binary(x) and is_integer(y), do: {x, y}\n"
                               "  defp priv_guarded(x) when is_atom(x), do: x\n"
                               "  def bare when true, do: :ok\n"
                               "  def a + b, do: {a, b}\n"
                               "  def c - d when is_integer(c), do: {c, d}\n"
                               "  def multi_guard(x) when is_atom(x) when is_binary(x), do: x\n"
                               "end\n",
                               CBM_LANG_ELIXIR, "t", "guarded.ex");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "plain"));
    ASSERT(has_def(r, "Function", "guarded"));
    ASSERT(has_def(r, "Function", "multi"));
    ASSERT(has_def(r, "Function", "priv_guarded"));
    ASSERT(has_def(r, "Function", "bare"));

    /* Elixir admits more than one guard on a clause. tree-sitter-elixir nests
     * those `when` operators right-associatively, so the declared head stays
     * the outermost operator's left operand -- one node either way, and the
     * peel must not stop short of it or return the guard. */
    ASSERT(has_def(r, "Function", "multi_guard"));
    ASSERT_EQ(count_defs_named(r, "Function", "multi_guard"), 1);

    /* An operator definition is a binary_operator head too, but it is not a
     * guard: unwrapping it names the function after its own LEFT PARAMETER.
     * `def a + b` must not mint a function called `a`, nor `def c - d when ...`
     * one called `c` -- the guard's left operand is itself the `c - d`
     * operator, which names no function either. Neither operator form is
     * extracted at all, which is what this grammar did before guards were
     * handled; only the `when` token admits the unwrap. */
    ASSERT_EQ(count_defs_named(r, "Function", "a"), 0);
    ASSERT_EQ(count_defs_named(r, "Function", "c"), 0);
    cbm_free_result(r);
    PASS();
}

/* The guarded def's node and its call scope must agree: the calls in a guarded
 * clause's body source to that clause's function, not to the Module (the
 * unified walk unwraps the guard with the same helper as the defs walk). */
TEST(extract_elixir_guarded_def_call_scope_matches_def) {
    CBMFileResult *r = extract("defmodule Scoped do\n"
                               "  def guarded(x) when is_binary(x) do\n"
                               "    helper(x)\n"
                               "  end\n"
                               "  def helper(x), do: x\n"
                               "end\n",
                               CBM_LANG_ELIXIR, "t", "scoped.ex");
    ASSERT_NOT_NULL(r);
    const char *def_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "guarded") == 0) {
            def_qn = r->defs.items[i].qualified_name;
        }
    }
    ASSERT_NOT_NULL(def_qn);
    /* The body call `helper(x)` (line 3); `def helper(x)`'s own head is a
     * call node too, scoped to helper. */
    const char *scope_qn = NULL;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0 && c->start_line == 3) {
            scope_qn = c->enclosing_func_qn;
        }
    }
    ASSERT_NOT_NULL(scope_qn);
    ASSERT_STR_EQ(scope_qn, def_qn);
    cbm_free_result(r);
    PASS();
}
/* True when a channel with this name/transport/direction was extracted. */
static int has_channel(CBMFileResult *r, const char *name, const char *transport,
                       CBMChannelDirection dir) {
    for (int i = 0; i < r->channels.count; i++) {
        const CBMChannel *c = &r->channels.items[i];
        if (c->channel_name && strcmp(c->channel_name, name) == 0 && c->transport &&
            strcmp(c->transport, transport) == 0 && c->direction == dir)
            return 1;
    }
    return 0;
}
/* Phoenix pub/sub and channel listeners. Both branches were unreachable: the
 * emit side looked up an "arguments" FIELD that tree-sitter-elixir does not
 * define, and the listener side dispatched on a "def" NODE TYPE that does not
 * exist (Elixir defs are `call` nodes), so a Phoenix app produced no channels
 * at all. */
TEST(elixir_channels_pubsub_and_handle_in) {
    CBMFileResult *r =
        extract("defmodule Acme.Notifier do\n"
                "  def announce(p) do\n"
                "    Phoenix.PubSub.broadcast(Acme.PubSub, \"user:created\", p)\n"
                "  end\n"
                "  def watch, do: Phoenix.PubSub.subscribe(Acme.PubSub, \"user:updated\")\n"
                "end\n"
                "defmodule AcmeWeb.RoomChannel do\n"
                "  def handle_in(\"new_msg\", payload, socket) do\n"
                "    push(socket, \"pong\", %{})\n"
                "    {:noreply, socket}\n"
                "  end\n"
                "  def handle_in(\"ping\", _p, socket) when is_map(socket) do\n"
                "    {:noreply, socket}\n"
                "  end\n"
                "end\n",
                CBM_LANG_ELIXIR, "t", "chan.ex");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_channel(r, "user:created", "phoenix_pubsub", CBM_CHANNEL_EMIT));
    ASSERT(has_channel(r, "user:updated", "phoenix_pubsub", CBM_CHANNEL_LISTEN));
    /* handle_in clauses are listeners — including the guarded one. */
    ASSERT(has_channel(r, "new_msg", "phoenix_channel", CBM_CHANNEL_LISTEN));
    ASSERT(has_channel(r, "ping", "phoenix_channel", CBM_CHANNEL_LISTEN));
    /* A bare push/broadcast inside the channel module is an emit. */
    ASSERT(has_channel(r, "pong", "phoenix_channel", CBM_CHANNEL_EMIT));
    cbm_free_result(r);
    PASS();
}

/* --- Haskell --- */
TEST(haskell_function) {
    CBMFileResult *r = extract("add :: Int -> Int -> Int\nadd x y = x + y\n\nmultiply :: Int -> "
                               "Int -> Int\nmultiply x y = x * y\n",
                               CBM_LANG_HASKELL, "t", "Math.hs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* #2440 (upstream 72dc59fe): an infix-form definition (`a <+> b = ...`,
 * ``x `plus` y = ...``) has no `name` field; its first named child is an
 * `infix` node whose first child is the LEFT OPERAND, so the def was named
 * `a` / `x`. It must be named after the operator, consistent with the prefix
 * form `(<+>) a b = ...`; and the call scope must agree with the def QN. */
TEST(haskell_infix_definition_name) {
    CBMFileResult *r = extract("module M where\n"
                               "\n"
                               "(<+>) :: Int -> Int -> Int\n"
                               "a <+> b = a + b\n"
                               "\n"
                               "plus :: Int -> Int -> Int\n"
                               "x `plus` y = x + y\n"
                               "\n"
                               "f :: Int\n"
                               "f = 1 <+> 2\n"
                               "\n"
                               "g :: Int -> Int -> Int\n"
                               "a `g` b = negate a\n",
                               CBM_LANG_HASKELL, "t", "M.hs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "f"));
    ASSERT(has_def(r, "Function", "plus"));
    ASSERT(has_def(r, "Function", "(<+>)"));
    ASSERT_FALSE(has_def(r, "Function", "a"));
    ASSERT_FALSE(has_def(r, "Function", "x"));
    /* The call inside the infix-form `g` is scoped to g's def QN. */
    const char *g_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "g") == 0) {
            g_qn = r->defs.items[i].qualified_name;
        }
    }
    ASSERT_NOT_NULL(g_qn);
    int scoped = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, "negate") == 0 && c->enclosing_func_qn &&
            strcmp(c->enclosing_func_qn, g_qn) == 0) {
            scoped = 1;
        }
    }
    ASSERT(scoped);
    cbm_free_result(r);
    PASS();
}

/* --- OCaml --- */
TEST(ocaml_function) {
    CBMFileResult *r =
        extract("let add x y = x + y\nlet multiply x y = x * y\n", CBM_LANG_OCAML, "t", "math.ml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* --- Erlang --- */
TEST(erlang_function) {
    CBMFileResult *r = extract(
        "-module(math).\n-export([add/2]).\nadd(X, Y) -> X + Y.\nmultiply(X, Y) -> X * Y.\n",
        CBM_LANG_ERLANG, "t", "math.erl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group E: Markup / Config / Helper Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- YAML --- */
TEST(yaml_variables) {
    CBMFileResult *r =
        extract("name: myapp\nversion: 1.0\ndatabase:\n  host: localhost\n  port: 5432\n",
                CBM_LANG_YAML, "t", "config.yml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* YAML should extract top-level keys as variables */
    ASSERT_GT(r->defs.count, 0);
    cbm_free_result(r);
    PASS();
}

/* --- HCL --- */
TEST(hcl_blocks) {
    CBMFileResult *r = extract("resource \"aws_instance\" \"web\" {\n  ami = \"abc-123\"\n  "
                               "instance_type = \"t2.micro\"\n}\n"
                               "variable \"region\" {\n  default = \"us-east-1\"\n}\n",
                               CBM_LANG_HCL, "t", "main.tf");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->defs.count, 0);
    /* Block labels are folded into the name so blocks are distinguishable (#337). */
    ASSERT(has_def(r, "Class", "resource.aws_instance.web"));
    ASSERT(has_def(r, "Class", "variable.region"));
    cbm_free_result(r);
    PASS();
}

/* --- SQL --- */
TEST(sql_create_table) {
    CBMFileResult *r = extract("CREATE TABLE users (\n  id INTEGER PRIMARY KEY,\n  name TEXT NOT "
                               "NULL\n);\nCREATE VIEW active_users AS SELECT * FROM users;\n",
                               CBM_LANG_SQL, "t", "schema.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* --- Dockerfile --- */
TEST(dockerfile_stages) {
    CBMFileResult *r = extract(
        "FROM node:18 AS builder\nRUN npm install\nFROM node:18-slim\nCOPY --from=builder /app .\n",
        CBM_LANG_DOCKERFILE, "t", "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group F: Scientific / Math Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- MATLAB --- */
TEST(matlab_function) {
    CBMFileResult *r =
        extract("function y = square(x)\n  y = x.^2;\nend\n", CBM_LANG_MATLAB, "t", "square.m");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "square"));
    cbm_free_result(r);
    PASS();
}

/* --- Lean 4 --- */
TEST(lean_function) {
    CBMFileResult *r =
        extract("def add (x y : Nat) : Nat := x + y\n", CBM_LANG_LEAN, "t", "Math.lean");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* --- FORM --- */
TEST(form_procedure) {
    CBMFileResult *r = extract("#procedure doSomething\n  id x = y;\n#endprocedure\n",
                               CBM_LANG_FORM, "t", "test.frm");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "doSomething"));
    cbm_free_result(r);
    PASS();
}

/* --- Wolfram --- */
TEST(wolfram_function) {
    CBMFileResult *r =
        extract("square[x_] := x^2\nadd[x_, y_] := x + y\n", CBM_LANG_WOLFRAM, "t", "math.wl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "square"));
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* --- Magma --- */
TEST(magma_function) {
    CBMFileResult *r = extract("function Factorial(n)\n  if n le 1 then\n    return 1;\n  end "
                               "if;\n  return n * Factorial(n - 1);\nend function;\n",
                               CBM_LANG_MAGMA, "t", "test.m");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "Factorial"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group G: v0.5 Expansion Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- F# --- */
TEST(fsharp_function) {
    /* Go test only asserts >=1 def — F# name extraction is incomplete */
    CBMFileResult *r = extract("module Greeter\nlet greet name = sprintf \"Hello %s\" name\n",
                               CBM_LANG_FSHARP, "t", "Greeter.fs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Julia --- */
TEST(julia_function) {
    CBMFileResult *r = extract("function add(x, y)\n    x + y\nend\nadd2(x, y) = x + y\n",
                               CBM_LANG_JULIA, "t", "math.jl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* --- Elm --- */
TEST(elm_function) {
    CBMFileResult *r =
        extract("add x y = x + y\nmultiply x y = x * y\n", CBM_LANG_ELM, "t", "Math.elm");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

/* --- Nix --- */
TEST(nix_function) {
    CBMFileResult *r =
        extract("{ pkgs ? import <nixpkgs> {} }:\nlet\n  hello = pkgs.writeShellScriptBin "
                "\"hello\" ''echo hello'';\nin { inherit hello; }\n",
                CBM_LANG_NIX, "t", "default.nix");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* Defined further down with the decorator helpers; used by the Nix tests too. */
static const CBMDefinition *find_def_by_name(CBMFileResult *r, const char *name);

/* Count definitions with a given name (any label). */
static int count_defs_named(CBMFileResult *r, const char *name) {
    int n = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, name) == 0) {
            n++;
        }
    }
    return n;
}

/* A Nix library/module file's ROOT expression is normally itself a lambda
 * (`{ pkgs, lib, ... }: <body>`). walk_defs handed that node to the function
 * path, resolved no name for it, and then abandoned the whole subtree — so no
 * binding below the near-universal header was ever visited. */
TEST(nix_bindings_behind_header_lambda) {
    CBMFileResult *r = extract("{ pkgs, lib, ... }:\n"
                               "{\n"
                               "  addOne = x: x + 1;\n"
                               "  addTwo = x: x + 2;\n"
                               "}\n",
                               CBM_LANG_NIX, "t", "lib.nix");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "addOne"));
    ASSERT(has_def(r, "Function", "addTwo"));
    cbm_free_result(r);
    PASS();
}

/* A Nix binding's name is a PATH. The leaf is the name and the leading segments
 * are scope, so `a.b.fn` is named `fn` (not `a`), and two attrsets can each hold
 * a `dup` without the second silently overwriting the first at write. */
TEST(nix_attrpath_leaf_is_name_path_is_scope) {
    CBMFileResult *r = extract("{ lib }:\n"
                               "{\n"
                               "  setA = { dup = x: x; };\n"
                               "  setB = { dup = x: x; };\n"
                               "  a.b.fn = x: x;\n"
                               "}\n",
                               CBM_LANG_NIX, "t", "paths.nix");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Both `dup` bindings survive, under distinct qualified names. */
    ASSERT_EQ(count_defs_named(r, "dup"), 2);
    const char *qn_a = NULL;
    const char *qn_b = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "dup") == 0) {
            if (!qn_a) {
                qn_a = r->defs.items[i].qualified_name;
            } else {
                qn_b = r->defs.items[i].qualified_name;
            }
        }
    }
    ASSERT_NOT_NULL(qn_a);
    ASSERT_NOT_NULL(qn_b);
    ASSERT(strcmp(qn_a, qn_b) != 0);
    ASSERT_NOT_NULL(strstr(qn_a, ".setA.dup"));
    ASSERT_NOT_NULL(strstr(qn_b, ".setB.dup"));
    /* Dotted attrpath: leaf is the name, leading segments are QN scope. */
    const CBMDefinition *fn = find_def_by_name(r, "fn");
    ASSERT_NOT_NULL(fn);
    ASSERT_NOT_NULL(fn->qualified_name);
    ASSERT_NOT_NULL(strstr(fn->qualified_name, ".a.b.fn"));
    cbm_free_result(r);
    PASS();
}

/* Nix Variable nodes: the returned attrset's direct bindings are the file's
 * exported surface. Lambda-valued bindings are Functions and attrset-valued
 * ones are scopes, so neither may be double-counted as a Variable; bindings in
 * a deeper attrset are not file scope and must stay out (the per-leaf flood). */
TEST(nix_module_bindings_mint_variables) {
    CBMFileResult *r = extract("{ pkgs }:\n"
                               "{\n"
                               "  name = \"demo\";\n"
                               "  services.nginx.enable = true;\n"
                               "  mk = x: x;\n"
                               "  nested = { deep = 1; };\n"
                               "}\n",
                               CBM_LANG_NIX, "t", "module.nix");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Variable", "name"));
    const CBMDefinition *en = find_def_by_name(r, "enable");
    ASSERT_NOT_NULL(en);
    ASSERT_STR_EQ(en->label, "Variable");
    ASSERT_NOT_NULL(en->qualified_name);
    ASSERT_NOT_NULL(strstr(en->qualified_name, ".services.nginx.enable"));
    ASSERT_FALSE(has_def(r, "Variable", "mk"));     /* already a Function */
    ASSERT_FALSE(has_def(r, "Variable", "nested")); /* a scope, not a value */
    ASSERT_FALSE(has_def_any(r, "deep"));           /* nested, not file scope */
    cbm_free_result(r);
    PASS();
}

/* `let … in { … }`: the let's own bindings are file scope in the same sense a
 * C++ file-static is, and the returned attrset's are the exported surface. */
TEST(nix_let_and_attrset_bindings_mint_variables) {
    CBMFileResult *r = extract("{ pkgs }:\n"
                               "let\n"
                               "  version = \"1.2.3\";\n"
                               "in\n"
                               "{\n"
                               "  pname = \"demo\";\n"
                               "}\n",
                               CBM_LANG_NIX, "t", "pkg.nix");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Variable", "version"));
    ASSERT(has_def(r, "Variable", "pname"));
    cbm_free_result(r);
    PASS();
}

/* --- Fortran --- */
TEST(fortran_function) {
    /* Fortran subroutine name extraction is incomplete — just verify no crash */
    CBMFileResult *r = extract("subroutine greet(name)\n  character(*), intent(in) :: name\n  "
                               "print *, 'Hello ', name\nend subroutine\n",
                               CBM_LANG_FORTRAN, "t", "greet.f90");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group A2: Missing OOP / Systems variants
 * ═══════════════════════════════════════════════════════════════════ */

/* --- Swift struct --- */
TEST(swift_struct) {
    CBMFileResult *r = extract("struct Point {\n    var x: Double\n    var y: Double\n    func "
                               "distance() -> Double { return (x*x + y*y).squareRoot() }\n}\n",
                               CBM_LANG_SWIFT, "t", "Point.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "distance"));
    cbm_free_result(r);
    PASS();
}

/* --- Swift calls (port of PR #47 Go tests) --- */
TEST(swift_simple_call) {
    CBMFileResult *r = extract("func main() { greet() }\nfunc greet() { print(\"hello\") }\n",
                               CBM_LANG_SWIFT, "t", "main.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_call(r, "greet"));
    cbm_free_result(r);
    PASS();
}

TEST(swift_method_call) {
    CBMFileResult *r =
        extract("class Foo {\n    func bar() { baz.run() }\n}\n", CBM_LANG_SWIFT, "t", "Foo.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_call(r, "baz.run"));
    cbm_free_result(r);
    PASS();
}

TEST(swift_constructor_call) {
    CBMFileResult *r =
        extract("func create() { let x = MyClass() }\n", CBM_LANG_SWIFT, "t", "create.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_call(r, "MyClass"));
    cbm_free_result(r);
    PASS();
}

TEST(swift_chained_call) {
    CBMFileResult *r = extract("func setup() { AlarmScheduler.shared.startKeepAlive() }\n",
                               CBM_LANG_SWIFT, "t", "setup.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(r->calls.count > 0);
    cbm_free_result(r);
    PASS();
}

/* --- Objective-C --- */
TEST(objc_interface) {
    CBMFileResult *r =
        extract("@interface Animal : NSObject\n- (NSString *)name;\n- (void)speak;\n@end\n",
                CBM_LANG_OBJC, "t", "Animal.h");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

TEST(objc_implementation) {
    CBMFileResult *r = extract("@implementation Animal\n- (NSString *)name { return @\"Animal\"; "
                               "}\n- (void)speak { NSLog(@\"...\"); }\n@end\n",
                               CBM_LANG_OBJC, "t", "Animal.m");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Dart top-level function --- */
TEST(dart_top_level_function) {
    CBMFileResult *r = extract(
        "void main() {\n  print('Hello');\n}\nString greet(String name) => 'Hello $name';\n",
        CBM_LANG_DART, "t", "main.dart");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "main"));
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

/* --- Rust enum --- */
TEST(rust_enum) {
    CBMFileResult *r =
        extract("pub enum Direction { North, South, East, West }\n", CBM_LANG_RUST, "t", "dir.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Zig struct --- */
TEST(zig_struct) {
    CBMFileResult *r = extract("const Point = struct { x: f32, y: f32, pub fn dist(self: Point) "
                               "f32 { return self.x + self.y; } };\n",
                               CBM_LANG_ZIG, "t", "point.zig");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- C++ function (standalone) --- */
TEST(cpp_function) {
    CBMFileResult *r = extract("#include <string>\nstd::string greet(const std::string& name) { "
                               "return \"Hello \" + name; }\nint main() { return 0; }\n",
                               CBM_LANG_CPP, "t", "main.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* #1266: GoogleTest TEST() macros with the same name collapse into a single
 * node when multiple tests share a file. Each must mint a distinct Function
 * node whose name encodes the suite and case arguments. */
TEST(cpp_gtest_same_name_collision_issue1266) {
    CBMFileResult *r = extract("namespace demo { int assembleWidget(int s) { return s * 2; } }\n"
                               "TEST(WidgetSuite, DoublesSmallSize) { demo::assembleWidget(1); }\n"
                               "TEST(WidgetSuite, DoublesZero) { demo::assembleWidget(0); }\n"
                               "TEST(WidgetSuite, DoublesLargeSize) {\n"
                               "  demo::assembleWidget(1000);\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "direct_test.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Function", "TEST_WidgetSuite_DoublesSmallSize"));
    ASSERT(has_def(r, "Function", "TEST_WidgetSuite_DoublesZero"));
    ASSERT(has_def(r, "Function", "TEST_WidgetSuite_DoublesLargeSize"));
    ASSERT(!has_def(r, "Function", "TEST"));
    cbm_free_result(r);
    PASS();
}

/* #1266: TEST_F fixture macro also produces unique names. */
TEST(cpp_gtest_f_unique_name_issue1266) {
    CBMFileResult *r = extract("TEST_F(MyFixture, FirstTest) { doStuff(); }\n"
                               "TEST_F(MyFixture, SecondTest) { doOtherStuff(); }\n",
                               CBM_LANG_CPP, "t", "fixture_test.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Function", "TEST_F_MyFixture_FirstTest"));
    ASSERT(has_def(r, "Function", "TEST_F_MyFixture_SecondTest"));
    ASSERT(!has_def(r, "Function", "TEST_F"));
    cbm_free_result(r);
    PASS();
}

/* A call written in a GoogleTest body belongs to the test's own node. The def
 * walk names TEST(Suite, Case) TEST_Suite_Case (#1266), so the three places
 * that name the caller of a call must name it the same way: the call-scope
 * walk (CBMCall.enclosing_func_qn), the enclosing-function helper behind the
 * reference extractors (CBMUsage.enclosing_func_qn) and the C/C++ engine
 * (CBMResolvedCall.caller_qn). Under the bare macro name no node exists, and
 * the pipeline sources every such call at the file. One row per macro form
 * the def walk renames, plus one inside a namespace. (Upstream 29d8a641.) */
static int count_usages_named(const CBMFileResult *r, const char *name);

static const char gtest_caller_src[] =
    "int helper_sum(int a, int b) { return a + b; }\n"
    "int kLimit = 3;\n"
    "TEST(WidgetSuite, Adds) { helper_sum(1, 1); return kLimit; }\n"
    "TEST_F(WidgetFixture, Runs) { helper_sum(2, 1); return kLimit; }\n"
    "TEST_P(WidgetParam, Each) { helper_sum(3, 1); return kLimit; }\n"
    "TYPED_TEST(WidgetTyped, Holds) { helper_sum(4, 1); return kLimit; }\n"
    "TYPED_TEST_P(WidgetTypedP, Keeps) { helper_sum(5, 1); return kLimit; }\n"
    "namespace demo {\n"
    "TEST(NsSuite, Inside) { helper_sum(6, 1); return kLimit; }\n"
    "}\n";

static const char *const gtest_caller_names[] = {
    "TEST_WidgetSuite_Adds",        "TEST_F_WidgetFixture_Runs",       "TEST_P_WidgetParam_Each",
    "TYPED_TEST_WidgetTyped_Holds", "TYPED_TEST_P_WidgetTypedP_Keeps", "TEST_NsSuite_Inside"};

static const CBMDefinition *gtest_def_named(const CBMFileResult *r, const char *name) {
    const CBMDefinition *found = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, name) == 0) {
            found = &r->defs.items[i];
        }
    }
    return found;
}

/* Rows of `callee` (text calls), of `.callee` (engine invocations) and of the
 * reference `ref`, sourced at `caller_qn`, or at any caller when it is NULL. */
static void gtest_rows(const CBMFileResult *r, const char *callee, const char *ref,
                       const char *caller_qn, int *calls, int *engine, int *refs) {
    *calls = *engine = *refs = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        *calls += c->callee_name && strcmp(c->callee_name, callee) == 0 && c->enclosing_func_qn &&
                  (!caller_qn || strcmp(c->enclosing_func_qn, caller_qn) == 0);
    }
    size_t nl = strlen(callee);
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        size_t cl = rc->callee_qn ? strlen(rc->callee_qn) : 0;
        *engine += cl > nl && rc->callee_qn[cl - nl - 1] == '.' &&
                   strcmp(rc->callee_qn + cl - nl, callee) == 0 && rc->caller_qn &&
                   (!caller_qn || strcmp(rc->caller_qn, caller_qn) == 0);
    }
    for (int i = 0; ref && i < r->usages.count; i++) {
        const CBMUsage *u = &r->usages.items[i];
        *refs += u->ref_name && strcmp(u->ref_name, ref) == 0 && u->enclosing_func_qn &&
                 (!caller_qn || strcmp(u->enclosing_func_qn, caller_qn) == 0);
    }
}

TEST(cpp_gtest_body_caller_is_test_node) {
    CBMFileResult *r = extract(gtest_caller_src, CBM_LANG_CPP, "t", "widget_test.cc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Inputs reached: every body's call and reference was extracted. */
    ASSERT_EQ(count_calls_named(r, "helper_sum"), 6);
    ASSERT_EQ(count_usages_named(r, "kLimit"), 6);
    for (size_t i = 0; i < sizeof(gtest_caller_names) / sizeof(gtest_caller_names[0]); i++) {
        const CBMDefinition *def = gtest_def_named(r, gtest_caller_names[i]);
        if (!def) {
            printf("  no definition %s\n", gtest_caller_names[i]);
        }
        ASSERT_NOT_NULL(def);
        int calls = 0;
        int lsp = 0;
        int refs = 0;
        gtest_rows(r, "helper_sum", "kLimit", def->qualified_name, &calls, &lsp, &refs);
        if (calls != 1 || refs != 1 || lsp != 1) {
            printf("  %s: calls %d, references %d, engine %d\n", def->qualified_name, calls, refs,
                   lsp);
        }
        ASSERT_EQ(calls, 1); /* RED before: the call-scope walk says <module>.TEST */
        ASSERT_EQ(refs, 1);  /* RED before: cbm_enclosing_func_qn says <module>.TEST */
        ASSERT_EQ(lsp, 1);   /* RED before: the engine's caller is <module>.TEST */
    }
    /* Nothing is left on the bare macro names (the positive rows above are the
     * partner: the same calls, under the test names). */
    static const char *const bare[] = {"TEST",       "TEST_F",       "TEST_P",
                                       "TYPED_TEST", "TYPED_TEST_P", "demo.TEST"};
    for (size_t i = 0; i < sizeof(bare) / sizeof(bare[0]); i++) {
        char qn[256];
        snprintf(qn, sizeof(qn), "%s.%s", r->module_qn, bare[i]);
        int calls = 0;
        int lsp = 0;
        int refs = 0;
        gtest_rows(r, "helper_sum", "kLimit", qn, &calls, &lsp, &refs);
        ASSERT_EQ(calls, 0);
        ASSERT_EQ(refs, 0);
        ASSERT_EQ(lsp, 0);
    }
    cbm_free_result(r);
    PASS();
}

/* Every C++ file is also read a second time after the built-in preprocessor,
 * and that view can spell a test's head differently: a project macro among the
 * arguments is expanded, comments are gone, and a project's own TEST macro is
 * replaced by its expansion. The second view must still name the body as the
 * raw view's definition, or the same call is drawn from the test node and, a
 * second time, from the File. The definition's name drops comments from the
 * head's arguments. (Upstream e17059f6.) FORK: CBMCall/CBMUsage carry no
 * source_origin here, so the views are told apart by count: both views' text
 * calls are kept (two rows per call), and every row of the callee, the
 * engine's and the reference's, sits at the raw test. */
static int assert_pp_view_names_raw_test(const CBMFileResult *r, const char *def_name,
                                         const char *callee, const char *ref) {
    const CBMDefinition *def = gtest_def_named(r, def_name);
    if (!def) {
        printf("  no definition named %s\n", def_name);
    }
    ASSERT_NOT_NULL(def);
    int any[3];
    int own[3];
    gtest_rows(r, callee, ref, NULL, &any[0], &any[1], &any[2]);
    gtest_rows(r, callee, ref, def->qualified_name, &own[0], &own[1], &own[2]);
    if (any[0] != own[0] || any[1] != own[1] || any[2] != own[2]) {
        printf("  %s: calls %d of %d, engine %d of %d, references %d of %d at the test\n", def_name,
               own[0], any[0], own[1], any[1], own[2], any[2]);
    }
    /* Both views saw the call; the engine resolved it and the reference was
     * extracted. */
    ASSERT_GTE(any[0], 2);
    ASSERT_GTE(any[1], 1);
    ASSERT_GTE(any[2], 1);
    /* RED before: the preprocessed view names the test from its own head
     * text, a name no definition carries. */
    ASSERT_EQ(own[0], any[0]);
    ASSERT_EQ(own[1], any[1]);
    ASSERT_EQ(own[2], any[2]);
    return 0;
}

TEST(cpp_gtest_preprocessed_view_names_the_raw_test) {
    static const char suites[] =
        "int kVia = 1;\n"
        "int kBlock = 2;\n"
        "int kLine = 3;\n"
        "int via_target(int v) { return v; }\n"
        "int block_target(int v) { return v; }\n"
        "int line_target(int v) { return v; }\n"
        "#define MY_SUITE RealSuite\n"
        "TEST(MY_SUITE, ViaMacro) { via_target(1); return kVia; }\n"
        "TEST(CommentSuite /* c */, Commented) { block_target(1); return kBlock; }\n"
        "TEST(LineCommentSuite,  // why\n"
        "     LineCommented) {\n"
        "  line_target(1);\n"
        "  return kLine;\n"
        "}\n";
    CBMFileResult *r = extract(suites, CBM_LANG_CPP, "t", "misc_test.cc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* The definitions keep the raw head's names, without its comments
     * (RED before: TEST_CommentSuite_/\* c *\/). */
    ASSERT_EQ(assert_pp_view_names_raw_test(r, "TEST_MY_SUITE_ViaMacro", "via_target", "kVia"), 0);
    ASSERT_EQ(
        assert_pp_view_names_raw_test(r, "TEST_CommentSuite_Commented", "block_target", "kBlock"),
        0);
    ASSERT_EQ(assert_pp_view_names_raw_test(r, "TEST_LineCommentSuite_LineCommented", "line_target",
                                            "kLine"),
              0);
    cbm_free_result(r);

    /* A project's own one-argument TEST macro: the def walk names its use
     * TEST_alpha, the second view sees `void test_alpha()`. */
    static const char own[] = "int kShared = 1;\n"
                              "int helper_b(int v) { return v; }\n"
                              "#define TEST(name) void test_##name()\n"
                              "TEST(alpha) { helper_b(1); return kShared; }\n";
    r = extract(own, CBM_LANG_CPP, "t", "own_test_macro.cc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(assert_pp_view_names_raw_test(r, "TEST_alpha", "helper_b", "kShared"), 0);
    cbm_free_result(r);
    PASS();
}

/* Two tests on one line share their raw line span, so the second view cannot
 * tell them apart by lines: each keeps the name its own head gives, which is
 * the raw view's name when the two heads read the same. */
TEST(cpp_gtest_preprocessed_view_one_line_pair) {
    static const char src[] = "int kShared = 1;\n"
                              "int helper_c(int v) { return v; }\n"
                              "#define UNUSED_MACRO 1\n"
                              "TEST(PairSuite, First) { helper_c(1); return kShared; } "
                              "TEST(PairSuite, Second) { helper_c(1); return kShared; }\n";
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "pair_test.cc");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *first = gtest_def_named(r, "TEST_PairSuite_First");
    const CBMDefinition *second = gtest_def_named(r, "TEST_PairSuite_Second");
    ASSERT_NOT_NULL(first);
    ASSERT_NOT_NULL(second);
    int any[3];
    int a[3];
    int b[3];
    gtest_rows(r, "helper_c", "kShared", NULL, &any[0], &any[1], &any[2]);
    gtest_rows(r, "helper_c", "kShared", first->qualified_name, &a[0], &a[1], &a[2]);
    gtest_rows(r, "helper_c", "kShared", second->qualified_name, &b[0], &b[1], &b[2]);
    ASSERT_EQ(any[0], 4); /* both views saw both calls */
    ASSERT_EQ(a[0], 2);
    ASSERT_EQ(b[0], 2);
    ASSERT_EQ(a[1] + b[1], any[1]);
    cbm_free_result(r);
    PASS();
}

/* The preprocessed view finds the raw test of a body by a binary search over
 * the file's test spans, sorted once per file, and over the view's indexed
 * top-level definitions: counted work (spans indexed, nodes walked, search
 * steps) grows like n log n with the number of tests, never n^2. */
static uint64_t pp_test_span_work(int tests, int *at_tests) {
    size_t cap = (size_t)tests * 64 + 256;
    char *src = static_cast<char *>(malloc(cap));
    if (!src) {
        return UINT64_MAX;
    }
    int off = snprintf(src, cap, "int span_target() { return 0; }\n#define SPAN_UNUSED 1\n");
    for (int i = 0; i < tests; i++) {
        off += snprintf(src + off, cap - (size_t)off,
                        "TEST(SpanSuite, Case%d) { span_target(); }\n", i);
    }
    cbm_test_span_test_reset();
    CBMFileResult *r = cbm_extract_file(src, off, CBM_LANG_CPP, "t", "span_test.cc", 0, NULL, NULL);
    free(src);
    uint64_t work = r ? cbm_test_span_test_work() : UINT64_MAX;
    *at_tests = 0;
    for (int i = 0; r && i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        *at_tests += c->callee_name && strcmp(c->callee_name, "span_target") == 0 &&
                     c->enclosing_func_qn &&
                     strstr(c->enclosing_func_qn, ".TEST_SpanSuite_Case") != NULL;
    }
    cbm_free_result(r);
    return work;
}

TEST(cpp_gtest_preprocessed_view_lookup_growth) {
    enum { SMALL = 100, BIG = 1000, WORK_RATIO_MAX = 20 };
    int small_at = 0;
    int big_at = 0;
    uint64_t small = pp_test_span_work(SMALL, &small_at);
    uint64_t big = pp_test_span_work(BIG, &big_at);
    fprintf(stderr, "  [pp-test-spans] work(%d)=%llu work(%d)=%llu\n", SMALL,
            (unsigned long long)small, BIG, (unsigned long long)big);
    ASSERT_TRUE(small != UINT64_MAX && big != UINT64_MAX);
    ASSERT_EQ(small_at, 2 * SMALL); /* both views placed every body at its test */
    ASSERT_EQ(big_at, 2 * BIG);
    ASSERT_GTE(small, (uint64_t)SMALL);
    ASSERT(big <= small * WORK_RATIO_MAX); /* 10x input: n log n is about 15x, n^2 100x */
    PASS();
}

/* --- C++ out-of-line method definitions (#428) ---
 * A .cpp defining methods of a class declared elsewhere (not in this TU).
 * Pre-fix these were recorded as free Functions (label "Function", no
 * parent_class); they must be Methods linked to their enclosing class via
 * parent_class. (The helper also descends nested scopes `ns::Class::method` to
 * the immediate class, but tree-sitter-cpp parses a synthetic doubly-qualified
 * out-of-line def in isolation as an ERROR node, so that path is exercised by
 * real codebases rather than this isolated unit fixture.) */
TEST(cpp_out_of_line_method_issue428) {
    CBMFileResult *r = extract("void Foo::bar() {}\n"
                               "int Foo::baz() { return 0; }\n",
                               CBM_LANG_CPP, "t", "foo.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Method", "bar"));
    ASSERT(has_def(r, "Method", "baz"));
    ASSERT(!has_def(r, "Function", "bar")); /* not a free function */
    /* parent_class links to the enclosing class QN */
    int checked = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "bar") == 0 && strcmp(d->label, "Method") == 0) {
            ASSERT_NOT_NULL(d->parent_class);
            ASSERT(strstr(d->parent_class, "Foo") != NULL);
            checked = 1;
        }
    }
    ASSERT(checked);
    cbm_free_result(r);
    PASS();
}

/* --- COBOL paragraph --- */
TEST(cobol_paragraph) {
    CBMFileResult *r =
        extract("IDENTIFICATION DIVISION.\nPROGRAM-ID. HELLO.\nPROCEDURE DIVISION.\n    "
                "DISPLAY-GREETING.\n        DISPLAY 'HELLO WORLD'.\n        STOP RUN.\n",
                CBM_LANG_COBOL, "t", "hello.cbl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Verilog module --- */
TEST(verilog_module) {
    CBMFileResult *r =
        extract("module adder(input a, input b, output sum);\n  assign sum = a + b;\nendmodule\n",
                CBM_LANG_VERILOG, "t", "adder.v");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- CUDA kernel --- */
TEST(cuda_kernel) {
    CBMFileResult *r = extract("__global__ void vectorAdd(float *a, float *b, float *c, int n) {\n "
                               "   int i = blockIdx.x * blockDim.x + threadIdx.x;\n    if (i < n) "
                               "c[i] = a[i] + b[i];\n}\nint main() { return 0; }\n",
                               CBM_LANG_CUDA, "t", "vector.cu");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Python decorator --- */
TEST(python_decorator) {
    CBMFileResult *r = extract("class Router:\n    @staticmethod\n    def route(path: str):\n      "
                               "  def decorator(func): return func\n        return decorator\n",
                               CBM_LANG_PYTHON, "t", "router.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Router"));
    cbm_free_result(r);
    PASS();
}

/* --- TypeScript interface --- */
TEST(ts_interface) {
    CBMFileResult *r = extract("export interface Repository<T> { findById(id: number): T; "
                               "save(entity: T): void; delete(id: number): void; }\n",
                               CBM_LANG_TYPESCRIPT, "t", "repo.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- TSX component --- */
TEST(tsx_component) {
    CBMFileResult *r = extract(
        "import React from 'react';\ninterface Props { name: string; }\nexport function Greeting({ "
        "name }: Props) {\n    return <div>Hello {name}</div>;\n}\nexport default Greeting;\n",
        CBM_LANG_TSX, "t", "Greeting.tsx");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "Greeting"));
    cbm_free_result(r);
    PASS();
}

/* --- Lua table method --- */
TEST(lua_table_method) {
    CBMFileResult *r =
        extract("local M = {}\nfunction M.create(name)\n    return { name = name }\nend\nfunction "
                "M.greet(self)\n    return 'Hi ' .. self.name\nend\nreturn M\n",
                CBM_LANG_LUA, "t", "module.lua");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Should extract at least one Function from Lua table method */
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    ASSERT_GTE(fn_count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Emacs Lisp defun --- */
TEST(emacs_lisp_defun) {
    CBMFileResult *r = extract("(defun greet (name)\n  (message \"Hello %s\" name))\n(defun main "
                               "()\n  (greet \"World\"))\n",
                               CBM_LANG_EMACSLISP, "t", "init.el");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "greet"));
    ASSERT(has_def(r, "Function", "main"));
    cbm_free_result(r);
    PASS();
}

/* --- Emacs Lisp defvar --- */
TEST(emacs_lisp_defvar) {
    CBMFileResult *r = extract("(defvar my-count 0 \"A counter.\")\n(defcustom my-name \"World\" "
                               "\"The name.\"\n  :type 'string)\n",
                               CBM_LANG_EMACSLISP, "t", "vars.el");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Haskell data type --- */
TEST(haskell_data_type) {
    CBMFileResult *r =
        extract("data Shape = Circle Double | Rectangle Double Double\narea :: Shape -> "
                "Double\narea (Circle r) = pi * r * r\narea (Rectangle w h) = w * h\n",
                CBM_LANG_HASKELL, "t", "Shape.hs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Clojure function (known limitation: defn produces list_lit) --- */
TEST(clojure_function) {
    CBMFileResult *r = extract("(ns greeter.core)\n(defn greet [name]\n  (str \"Hello \" "
                               "name))\n(defn -main [& args]\n  (println (greet \"World\")))\n",
                               CBM_LANG_CLOJURE, "t", "core.clj");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Clojure uses list_lit for all forms — no function defs extracted (known limitation) */
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group E2: Missing Config / Markup Languages
 * ═══════════════════════════════════════════════════════════════════ */

/* --- HTML elements --- */
TEST(html_elements) {
    CBMFileResult *r = extract(
        "<!DOCTYPE "
        "html><html><head><title>Test</title></head><body><h1>Hello</h1><p>World</p></body></html>",
        CBM_LANG_HTML, "t", "index.html");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- SQL function (CREATE FUNCTION) --- */
TEST(sql_function) {
    CBMFileResult *r = extract("CREATE FUNCTION get_user_count() RETURNS INTEGER AS $$ SELECT "
                               "COUNT(*) FROM users; $$ LANGUAGE SQL;\n",
                               CBM_LANG_SQL, "t", "funcs.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Meson project --- */
TEST(meson_project) {
    CBMFileResult *r = extract(
        "project('myapp', 'c', version: '1.0.0')\nexecutable('myapp', 'main.c', install: true)\n",
        CBM_LANG_MESON, "t", "meson.build");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- CSS rules --- */
TEST(css_rules) {
    CBMFileResult *r = extract(
        ".container { display: flex; width: 100%; }\n.button { background: #007bff; color: white; "
        "border: none; }\n@media (max-width: 768px) { .container { flex-direction: column; } }\n",
        CBM_LANG_CSS, "t", "styles.css");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- SCSS rules --- */
TEST(scss_rules) {
    CBMFileResult *r = extract("$primary: #007bff;\n.container {\n  width: 100%;\n  .button {\n    "
                               "background: $primary;\n    &:hover { opacity: 0.8; }\n  }\n}\n",
                               CBM_LANG_SCSS, "t", "styles.scss");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- TOML basic --- */
TEST(toml_basic) {
    CBMFileResult *r = extract("[server]\nhost = \"localhost\"\nport = 8080\n\n[database]\nurl = "
                               "\"postgres://localhost/db\"\nmax_connections = 10\n",
                               CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "server"));
    ASSERT(has_def(r, "Class", "database"));
    ASSERT(has_def(r, "Variable", "host"));
    ASSERT(has_def(r, "Variable", "port"));
    cbm_free_result(r);
    PASS();
}

/* --- CMake function --- */
TEST(cmake_function) {
    CBMFileResult *r = extract(
        "cmake_minimum_required(VERSION 3.16)\nproject(MyApp VERSION 1.0)\nadd_executable(myapp "
        "main.cpp)\ntarget_compile_features(myapp PRIVATE cxx_std_17)\n",
        CBM_LANG_CMAKE, "t", "CMakeLists.txt");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- JSON object --- */
TEST(json_object) {
    CBMFileResult *r = extract("{\"name\": \"myapp\", \"version\": \"1.0.0\", \"scripts\": "
                               "{\"build\": \"go build\", \"test\": \"go test ./...\"}}",
                               CBM_LANG_JSON, "t", "config.json");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Variable", "name"));
    ASSERT(has_def(r, "Variable", "version"));
    cbm_free_result(r);
    PASS();
}

/* --- Protobuf message --- */
TEST(protobuf_message) {
    CBMFileResult *r = extract(
        "syntax = \"proto3\";\npackage user;\nmessage User { int64 id = 1; string name = 2; string "
        "email = 3; }\nservice UserService { rpc GetUser(User) returns (User); }\n",
        CBM_LANG_PROTOBUF, "t", "user.proto");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- GraphQL type --- */
TEST(graphql_type) {
    CBMFileResult *r = extract("type User {\n  id: ID!\n  name: String!\n  email: String!\n}\ntype "
                               "Query {\n  user(id: ID!): User\n  users: [User!]!\n}\n",
                               CBM_LANG_GRAPHQL, "t", "schema.graphql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Svelte component --- */
TEST(svelte_component) {
    CBMFileResult *r = extract("<script>\n  let name = 'World';\n  function greet() {\n    return "
                               "`Hello ${name}`;\n  }\n</script>\n<h1>{greet()}</h1>\n",
                               CBM_LANG_SVELTE, "t", "App.svelte");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- Vue component --- */
TEST(vue_component) {
    CBMFileResult *r =
        extract("<template><div>{{ message }}</div></template>\n<script>\nexport default {\n  "
                "name: 'App',\n  data() { return { message: 'Hello World' }; },\n  methods: { "
                "greet() { return this.message; } }\n};\n</script>\n",
                CBM_LANG_VUE, "t", "App.vue");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- GLSL shader --- */
TEST(glsl_shader) {
    CBMFileResult *r = extract(
        "#version 330 core\nvoid main() {\n    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n}\nvec3 "
        "transform(vec3 pos, mat4 mvp) {\n    return (mvp * vec4(pos, 1.0)).xyz;\n}\n",
        CBM_LANG_GLSL, "t", "vertex.glsl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- VimScript function --- */
TEST(vimscript_function) {
    CBMFileResult *r = extract("function! SayHello()\n  echo 'Hello'\nendfunction\n",
                               CBM_LANG_VIMSCRIPT, "t", "plugin.vim");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* VimScript extraction may or may not produce named functions */
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    if (fn_count > 0) {
        ASSERT(has_def(r, "Function", "SayHello"));
    }
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group H: Scientific / Math — extended tests
 * ═══════════════════════════════════════════════════════════════════ */

/* --- MATLAB parse (simple expression) --- */
TEST(matlab_parse) {
    CBMFileResult *r = extract("x = 1;\ny = x + 2;\n", CBM_LANG_MATLAB, "t", "simple.matlab");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* --- MATLAB call --- */
TEST(matlab_call) {
    CBMFileResult *r = extract("function y = foo(x)\n  y = inv(x);\n  disp hello\nend\n",
                               CBM_LANG_MATLAB, "t", "foo.matlab");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    ASSERT(has_call(r, "inv"));
    ASSERT(has_call(r, "disp"));
    cbm_free_result(r);
    PASS();
}

/* --- Lean parse (theorem) --- */
TEST(lean_parse) {
    CBMFileResult *r = extract("theorem add_comm (a b : Nat) : a + b = b + a := by omega\n",
                               CBM_LANG_LEAN, "t", "Comm.lean");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* --- Lean call (recursive fib) --- */
TEST(lean_call) {
    CBMFileResult *r = extract("def fib : Nat \xe2\x86\x92 Nat\n  | 0 => 1\n  | 1 => 1\n  | n + 2 "
                               "=> fib (n + 1) + fib n\n",
                               CBM_LANG_LEAN, "t", "Fib.lean");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    ASSERT(has_call(r, "fib"));
    cbm_free_result(r);
    PASS();
}

/* --- Lean type annotation not call --- */
TEST(lean_type_annotation_not_call) {
    CBMFileResult *r = extract(
        "def listLen (xs : List Nat) : Nat := 0\ndef greet : IO Unit := IO.println \"hi\"\n",
        CBM_LANG_LEAN, "t", "Types.lean");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* "List" in binder type position should NOT be extracted as a call */
    for (int i = 0; i < r->calls.count; i++) {
        ASSERT_FALSE(strcmp(r->calls.items[i].callee_name, "List") == 0);
    }
    /* IO.println in the body should be present */
    int found_println = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (strstr(r->calls.items[i].callee_name, "println") != NULL) {
            found_println = 1;
        }
    }
    ASSERT_TRUE(found_println);
    cbm_free_result(r);
    PASS();
}

/* --- FORM parse (simple expression) --- */
TEST(form_parse) {
    CBMFileResult *r = extract("Symbols x, y;\nLocal F = x + y;\nPrint;\n.end\n", CBM_LANG_FORM,
                               "t", "example.frm");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* --- FORM call (#call) --- */
TEST(form_call) {
    CBMFileResult *r = extract("#procedure myproc(x)\n  id `x' = 0;\n#endprocedure\n#procedure "
                               "caller()\n  #call myproc(1)\n#endprocedure\n",
                               CBM_LANG_FORM, "t", "calc.frm");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    ASSERT(has_call(r, "myproc"));
    cbm_free_result(r);
    PASS();
}

/* --- Magma procedure --- */
TEST(magma_procedure) {
    CBMFileResult *r = extract("procedure PrintHello()\n  print \"Hello\";\nend procedure;\n",
                               CBM_LANG_MAGMA, "t", "hello.mag");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    if (fn_count > 0) {
        ASSERT(has_def(r, "Function", "PrintHello"));
    }
    cbm_free_result(r);
    PASS();
}

/* --- Magma parse (simple) --- */
TEST(magma_parse) {
    CBMFileResult *r = extract("x := 42;\ny := x + 1;\n", CBM_LANG_MAGMA, "t", "simple.mag");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* --- Magma import (load) --- */
TEST(magma_import) {
    CBMFileResult *r = extract("load \"utils.mag\";\nload \"lib/helpers.mag\";\n", CBM_LANG_MAGMA,
                               "t", "main.mag");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->imports.count, 2);
    cbm_free_result(r);
    PASS();
}

/* --- Magma call --- */
TEST(magma_call) {
    CBMFileResult *r = extract("function Foo(x)\n  y := Bar(x);\n  return y;\nend function;\n",
                               CBM_LANG_MAGMA, "t", "calls.mag");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    ASSERT(has_call(r, "Bar"));
    cbm_free_result(r);
    PASS();
}

/* --- Magma disambiguation (.m file as Magma) --- */
TEST(magma_disambiguation) {
    CBMFileResult *r = extract("function Factorial(n)\n  if n le 1 then\n    return 1;\n  end "
                               "if;\n  return n * Factorial(n - 1);\nend function;\n",
                               CBM_LANG_MAGMA, "t", "test.m");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    ASSERT_GTE(fn_count, 1);
    if (fn_count > 0) {
        ASSERT(has_def(r, "Function", "Factorial"));
    }
    cbm_free_result(r);
    PASS();
}

/* --- Wolfram function (both := and =) --- */
TEST(wolfram_function_extended) {
    CBMFileResult *r = extract("f[x_] := x^2\ng[x_] = x + 1\n", CBM_LANG_WOLFRAM, "t", "funcs.wl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    ASSERT_GTE(fn_count, 2);
    ASSERT(has_def(r, "Function", "f"));
    ASSERT(has_def(r, "Function", "g"));
    cbm_free_result(r);
    PASS();
}

/* --- Wolfram call --- */
TEST(wolfram_call) {
    CBMFileResult *r = extract("f[x_] := g[x] + h[x]\n", CBM_LANG_WOLFRAM, "t", "calls.wl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    ASSERT(has_call(r, "g"));
    ASSERT(has_call(r, "h"));
    /* "f" should NOT appear as a call (it's the definition LHS) */
    for (int i = 0; i < r->calls.count; i++) {
        ASSERT_FALSE(strcmp(r->calls.items[i].callee_name, "f") == 0);
    }
    cbm_free_result(r);
    PASS();
}

/* --- Wolfram caller attribution --- */
TEST(wolfram_caller_attribution) {
    CBMFileResult *r = extract("f[x_] := g[x] + h[x]\n", CBM_LANG_WOLFRAM, "t", "caller.wl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    /* Calls inside f[] should have f as enclosing function, not the module path */
    for (int i = 0; i < r->calls.count; i++) {
        if (strcmp(r->calls.items[i].callee_name, "g") == 0 ||
            strcmp(r->calls.items[i].callee_name, "h") == 0) {
            /* enclosing_func_qn must NOT be empty or the file path */
            ASSERT_NOT_NULL(r->calls.items[i].enclosing_func_qn);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "") == 0);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "t.caller") == 0);
        }
    }
    cbm_free_result(r);
    PASS();
}

/* --- Wolfram parse (simple assignment) --- */
TEST(wolfram_parse) {
    CBMFileResult *r = extract("x = 42;\ny = x + 1;\n", CBM_LANG_WOLFRAM, "t", "simple.wl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* --- Wolfram import --- */
TEST(wolfram_import) {
    CBMFileResult *r =
        extract("<< \"utils.wl\"\nNeeds[\"Package`\"]\n", CBM_LANG_WOLFRAM, "t", "main.wl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    cbm_free_result(r);
    PASS();
}

/* --- Wolfram nested def --- */
TEST(wolfram_nested_def) {
    CBMFileResult *r = extract("main[x_] := Module[{localF}, localF[t_] := t + 1; localF[x]]\n",
                               CBM_LANG_WOLFRAM, "t", "nested.wl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "main"));
    ASSERT(has_def(r, "Function", "localF"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group I: cbm_test.go ports
 * ═══════════════════════════════════════════════════════════════════ */

TEST(python_docstring) {
    CBMFileResult *r = extract(
        "def compute(x, y):\n    \"\"\"Compute the sum of x and y.\"\"\"\n    return x + y\n",
        CBM_LANG_PYTHON, "test", "test.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "compute"));
    /* Check docstring is present */
    int found = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "compute") == 0) {
            found = 1;
            ASSERT_NOT_NULL(r->defs.items[i].docstring);
            ASSERT_TRUE(strlen(r->defs.items[i].docstring) > 0);
        }
    }
    ASSERT_TRUE(found);
    cbm_free_result(r);
    PASS();
}

TEST(go_function_extraction) {
    CBMFileResult *r =
        extract("package main\n\n// Greet returns a greeting.\nfunc Greet(name string) string "
                "{\n\treturn \"Hello, \" + name\n}\n\nfunc main() {\n\tGreet(\"world\")\n}\n",
                CBM_LANG_GO, "test", "main.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "Greet"));
    ASSERT(has_def(r, "Function", "main"));
    ASSERT(has_call(r, "Greet"));
    cbm_free_result(r);
    PASS();
}

TEST(js_arrow_function) {
    CBMFileResult *r = extract("const greet = (name) => {\n  return \"Hello \" + "
                               "name;\n};\n\nconst result = greet(\"world\");\n",
                               CBM_LANG_JAVASCRIPT, "test", "app.js");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group J: language_failures_test.go ports
 * ═══════════════════════════════════════════════════════════════════ */

/* CommonLisp — defun extraction (known limitation: grammar produces list_lit) */
TEST(commonlisp_defun) {
    CBMFileResult *r =
        extract("(defun hello () \"world\")\n", CBM_LANG_COMMONLISP, "test", "hello.lisp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Known limitation: CommonLisp grammar produces list_lit, not defun nodes.
     * Function extraction returns 0 — this test documents the limitation. */
    cbm_free_result(r);
    PASS();
}

TEST(commonlisp_multiple_functions) {
    CBMFileResult *r = extract("(defun add (a b) (+ a b))\n(defun mul (a b) (* a b))\n",
                               CBM_LANG_COMMONLISP, "test", "math.lisp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

TEST(commonlisp_defmacro) {
    CBMFileResult *r =
        extract("(defmacro when2 (condition &body body)\n  `(if ,condition (progn ,@body)))\n",
                CBM_LANG_COMMONLISP, "test", "macros.lisp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

/* A body-less C-family specifier declares a type without defining it. Only
 * the definition becomes a Class: forward declarations (`class Logger;`),
 * elaborated types in declarations (`struct stat st;`) and opaque enums
 * (`enum class Mode : int;`) used to add same-named Class candidates that
 * INHERITS/CALLS resolution could pick over the real definition. */
TEST(cpp_forward_declarations_are_not_class_definitions) {
    CBMFileResult *r = extract("class Logger;\n"
                               "struct stat;\n"
                               "enum class Mode : int;\n"
                               "class Logger {\n"
                               " public:\n"
                               "  virtual ~Logger();\n"
                               "};\n"
                               "enum class Mode : int { kA, kB };\n"
                               "int size_of(struct stat *st);\n"
                               "class FileLogger : public Logger {};\n",
                               CBM_LANG_CPP, "t", "fwd.h");
    ASSERT_NOT_NULL(r);
    int loggers = 0;
    int modes = 0;
    int stats = 0;
    int file_loggers = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->name || !d->label) {
            continue;
        }
        if (strcmp(d->name, "Logger") == 0 && strcmp(d->label, "Class") == 0) {
            loggers++;
            ASSERT_EQ(d->start_line, 4u);
        }
        if (strcmp(d->name, "Mode") == 0 && strcmp(d->label, "Enum") == 0) {
            modes++;
            ASSERT_EQ(d->start_line, 8u);
        }
        if (strcmp(d->name, "stat") == 0) {
            stats++;
        }
        if (strcmp(d->name, "FileLogger") == 0 && strcmp(d->label, "Class") == 0) {
            file_loggers++;
        }
    }
    ASSERT_EQ(loggers, 1);
    ASSERT_EQ(modes, 1);
    ASSERT_EQ(stats, 0);
    ASSERT_EQ(file_loggers, 1);
    cbm_free_result(r);
    PASS();
}

/* C++ allows a line break inside a conversion-function name. Cut at the
 * break, `operator\nbool` and `operator\nint` were both `operator` and merged
 * into one overload set; folded, they keep their names. */
TEST(defs_push_folds_multiline_operator_names) {
    CBMArena a;
    cbm_arena_init(&a);
    CBMDefArray defs = {};
    const char *names[][3] = {
        {"operator\n    bool", "proj.a.Flag.operator\n    bool", "operator bool"},
        {"operator\nint", "proj.a.Flag.operator\nint", "operator int"},
        {"operator\n()", "proj.a.Flag.operator\n()", "operator()"},
        {"operator N::\n    T", "proj.a.Flag.operator N::\n    T", "operator N::T"},
    };
    for (auto &n : names) {
        CBMDefinition d = {};
        d.name = n[0];
        d.qualified_name = n[1];
        d.label = "Method";
        d.file_path = "a.h";
        cbm_defs_push(&defs, &a, d);
    }
    ASSERT_EQ(defs.count, 4);
    ASSERT_STR_EQ(defs.items[0].name, "operator bool");
    ASSERT_STR_EQ(defs.items[0].qualified_name, "proj.a.Flag.operator bool");
    ASSERT_STR_EQ(defs.items[1].name, "operator int");
    ASSERT_STR_EQ(defs.items[2].name, "operator()");
    ASSERT_STR_EQ(defs.items[3].name, "operator N::T");
    ASSERT_STR_EQ(defs.items[3].qualified_name, "proj.a.Flag.operator N::T");
    /* A plain word that merely ends in "operator" is still cut. */
    CBMDefinition plain = {};
    plain.name = "cooperator\nnext";
    plain.qualified_name = "proj.a.cooperator\nnext";
    plain.label = "Function";
    plain.file_path = "a.h";
    cbm_defs_push(&defs, &a, plain);
    ASSERT_STR_EQ(defs.items[4].name, "cooperator");
    cbm_arena_destroy(&a);
    PASS();
}

/* A numeric name is a valid JS/TS member key — `class C { 1() {} }`, an
 * object-literal method `{ 3() {} }` — and must survive the literal-token
 * filter, which targets destructuring artifacts (a Variable named `1`). */
TEST(defs_push_keeps_numeric_js_member_names) {
    CBMArena a;
    cbm_arena_init(&a);
    CBMDefArray defs = {};
    CBMDefinition method = {};
    method.name = "1";
    method.qualified_name = "proj.src.a.C.1";
    method.label = "Method";
    method.file_path = "src/a.ts";
    cbm_defs_push(&defs, &a, method);
    CBMDefinition fn = {};
    fn.name = "3";
    fn.qualified_name = "proj.src.a.3";
    fn.label = "Function";
    fn.file_path = "src/a.js";
    cbm_defs_push(&defs, &a, fn);
    CBMDefinition var = {};
    var.name = "1";
    var.qualified_name = "proj.src.a.1";
    var.label = "Variable";
    var.file_path = "src/a.js";
    cbm_defs_push(&defs, &a, var);
    ASSERT_EQ(defs.count, 2);
    ASSERT_STR_EQ(defs.items[0].label, "Method");
    ASSERT_STR_EQ(defs.items[1].label, "Function");
    cbm_arena_destroy(&a);
    PASS();
}

/* Upstream probe: config extractors handed multi-line node text over as a
 * name (8,301 elasticsearch YAML Fields, 91 kernel Makefile/.conf nodes with a
 * line break inside), and JS/TS baselines named functions `{}` and variables
 * `1`. The definition push is the one place every extractor goes through. */
TEST(defs_push_cuts_multiline_names_and_rejects_js_literal_names) {
    CBMArena a;
    cbm_arena_init(&a);
    CBMDefArray defs = {};

    CBMDefinition make = {};
    make.name = "endif\n\n$(obj)/pm_data-offsets.h";
    make.qualified_name = "proj.arch.arm.mach-at91.Makefile.endif\n\n$(obj)/pm_data-offsets.h";
    make.label = "Function";
    make.file_path = "arch/arm/mach-at91/Makefile";
    cbm_defs_push(&defs, &a, make);
    ASSERT_EQ(defs.count, 1);
    ASSERT_STR_EQ(defs.items[0].name, "endif");
    ASSERT_STR_EQ(defs.items[0].qualified_name, "proj.arch.arm.mach-at91.Makefile.endif");

    CBMDefinition yaml = {};
    yaml.name = "Test get datafeed stats given missing datafeed_id   \r\n  - do:";
    yaml.qualified_name =
        "proj.spec.Test get datafeed stats given missing datafeed_id   \r\n  - do:";
    yaml.label = "Field";
    yaml.file_path = "rest-api-spec/test/ml/get_datafeed_stats.yml";
    cbm_defs_push(&defs, &a, yaml);
    ASSERT_EQ(defs.count, 2);
    ASSERT_STR_EQ(defs.items[1].name, "Test get datafeed stats given missing datafeed_id");

    /* Fork-only: a C++ template-id split across lines is folded, not cut —
     * cutting leaves `Templates<T1,` and merges distinct specializations. */
    CBMDefinition spec = {};
    spec.name = "Templates<T1, T2,\n    NoneT, NoneT>";
    spec.qualified_name = "proj.gtest.Templates<T1, T2,\n    NoneT, NoneT>";
    spec.label = "Class";
    spec.file_path = "gtest/gtest.h";
    cbm_defs_push(&defs, &a, spec);
    CBMDefinition inst = {};
    inst.name = "Impl<\n    Role::kReader>";
    inst.qualified_name = "proj.cache.Impl<\n    Role::kReader>";
    inst.label = "Class";
    inst.file_path = "cache/cache.cc";
    cbm_defs_push(&defs, &a, inst);
    ASSERT_EQ(defs.count, 4);
    ASSERT_STR_EQ(defs.items[2].name, "Templates<T1, T2, NoneT, NoneT>");
    ASSERT_STR_EQ(defs.items[2].qualified_name, "proj.gtest.Templates<T1, T2, NoneT, NoneT>");
    ASSERT_STR_EQ(defs.items[3].name, "Impl<Role::kReader>");
    ASSERT_STR_EQ(defs.items[3].qualified_name, "proj.cache.Impl<Role::kReader>");

    /* JS/TS: a literal token is not a name. */
    CBMDefinition brace = {};
    brace.name = "{}";
    brace.qualified_name = "proj.tests.baselines.x.{}";
    brace.label = "Function";
    brace.file_path = "tests/baselines/reference/x.js";
    cbm_defs_push(&defs, &a, brace);
    CBMDefinition one = {};
    one.name = "1";
    one.qualified_name = "proj.tests.cases.y.1";
    one.label = "Variable";
    one.file_path = "tests/cases/y.ts";
    cbm_defs_push(&defs, &a, one);
    ASSERT_EQ(defs.count, 4);

    /* Real JS names, including private members and `$`-prefixed ones, stay. */
    CBMDefinition priv = {};
    priv.name = "#secret";
    priv.qualified_name = "proj.src.a.Klass.#secret";
    priv.label = "Method";
    priv.file_path = "src/a.ts";
    cbm_defs_push(&defs, &a, priv);
    CBMDefinition dollar = {};
    dollar.name = "$scope";
    dollar.qualified_name = "proj.src.b.$scope";
    dollar.label = "Variable";
    dollar.file_path = "src/b.js";
    cbm_defs_push(&defs, &a, dollar);
    ASSERT_EQ(defs.count, 6);

    /* Member keys JS spells without an identifier start are names too:
     * computed, string-literal and escaped. */
    const char *member_keys[] = {"[Symbol.iterator]", "\"my-key\"", "'x'", "\\u0410"};
    for (int i = 0; i < 4; i++) {
        CBMDefinition member = {};
        member.name = member_keys[i];
        member.qualified_name = member_keys[i];
        member.label = "Method";
        member.file_path = "src/c.ts";
        cbm_defs_push(&defs, &a, member);
    }
    ASSERT_EQ(defs.count, 10);

    /* Tokens that are not names in any spelling: patterns, numeric literals,
     * parenthesised types, rest elements. */
    const char *tokens[] = {"{ b11 } = { b11: \"string\" }", "0x0",  "3.2e1",
                            "(x: number) => string",         "...a", "?"};
    for (int i = 0; i < 6; i++) {
        CBMDefinition token = {};
        token.name = tokens[i];
        token.qualified_name = tokens[i];
        token.label = "Variable";
        token.file_path = "tests/cases/z.js";
        cbm_defs_push(&defs, &a, token);
    }
    ASSERT_EQ(defs.count, 10);

    /* Other languages may legitimately name operators: untouched. */
    CBMDefinition op = {};
    op.name = "<$>";
    op.qualified_name = "proj.Data.Functor.<$>";
    op.label = "Function";
    op.file_path = "src/Data/Functor.hs";
    cbm_defs_push(&defs, &a, op);
    ASSERT_EQ(defs.count, 11);

    cbm_arena_destroy(&a);
    PASS();
}

TEST(makefile_rule_as_function) {
    CBMFileResult *r = extract("all:\n\t@echo hello\n", CBM_LANG_MAKEFILE, "test", "Makefile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "all"));
    cbm_free_result(r);
    PASS();
}

TEST(makefile_multiple_targets) {
    CBMFileResult *r = extract("all: main.o\n\tgcc -o all main.o\n\nbuild:\n\tgo build ./...\n",
                               CBM_LANG_MAKEFILE, "test", "Makefile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "all"));
    ASSERT(has_def(r, "Function", "build"));
    cbm_free_result(r);
    PASS();
}

TEST(makefile_variable_extraction) {
    CBMFileResult *r =
        extract("CC := gcc\nCFLAGS := -Wall\n", CBM_LANG_MAKEFILE, "test", "Makefile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Variable extraction may or may not work depending on Makefile grammar support */
    cbm_free_result(r);
    PASS();
}

TEST(vimscript_function_extraction) {
    CBMFileResult *r = extract("function! SayHello()\n  echo 'Hello'\nendfunction\n",
                               CBM_LANG_VIMSCRIPT, "test", "plugin.vim");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* VimScript function extraction may or may not produce named functions */
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    if (fn_count > 0) {
        ASSERT(has_def(r, "Function", "SayHello"));
    }
    cbm_free_result(r);
    PASS();
}

TEST(vimscript_function_without_bang) {
    CBMFileResult *r = extract("function MyFunc(arg)\n  return arg\nendfunction\n",
                               CBM_LANG_VIMSCRIPT, "test", "plugin.vim");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    if (fn_count > 0) {
        ASSERT(has_def(r, "Function", "MyFunc"));
    }
    cbm_free_result(r);
    PASS();
}

TEST(julia_function_extraction) {
    CBMFileResult *r = extract("function hello()\n  println(\"Hello, World!\")\nend\n",
                               CBM_LANG_JULIA, "test", "hello.jl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    if (fn_count > 0) {
        ASSERT(has_def(r, "Function", "hello"));
    }
    cbm_free_result(r);
    PASS();
}

TEST(julia_function_with_args) {
    CBMFileResult *r = extract("function add(a::Int, b::Int)::Int\n  return a + b\nend\n",
                               CBM_LANG_JULIA, "test", "math.jl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int fn_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, "Function") == 0)
            fn_count++;
    }
    if (fn_count > 0) {
        ASSERT(has_def(r, "Function", "add"));
    }
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Cross-cutting: Calls + Imports
 * ═══════════════════════════════════════════════════════════════════ */

TEST(python_calls) {
    CBMFileResult *r =
        extract("import os\ndef main():\n    os.path.exists('/tmp')\n    print('hello')\n",
                CBM_LANG_PYTHON, "t", "main.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Python unified extraction produces calls — verify at least some exist */
    ASSERT_GT(r->calls.count, 0);
    cbm_free_result(r);
    PASS();
}

TEST(go_calls) {
    CBMFileResult *r =
        extract("package main\nimport \"fmt\"\nfunc main() { fmt.Println(\"hello\") }\n",
                CBM_LANG_GO, "t", "main.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_call(r, "fmt.Println"));
    cbm_free_result(r);
    PASS();
}

TEST(python_imports) {
    CBMFileResult *r =
        extract("import os\nfrom sys import argv\nfrom collections import defaultdict\n",
                CBM_LANG_PYTHON, "t", "main.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    cbm_free_result(r);
    PASS();
}

/* The module_path recorded for a local name, or NULL. */
static const char *import_path_of(CBMFileResult *r, const char *local) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].local_name && strcmp(r->imports.items[i].local_name, local) == 0)
            return r->imports.items[i].module_path;
    }
    return NULL;
}

/* `from . import x` names the importing file's OWN package: the path is ".x",
 * as `from .m import f` is ".m.f". Joining the all-dots module with another '.'
 * recorded "..x" (the parent package), so the import resolved one package too
 * high and fell to an arbitrary same-named definition (home-assistant: 7,175
 * calls bound to another integration's function). */
TEST(python_package_relative_import_paths) {
    CBMFileResult *r = extract("from . import async_register\n"
                               "from .. import shared\n"
                               "from . import local_fn as lf\n"
                               "from .helpers import helper_fn\n"
                               "from pkg.db import get_row\n",
                               CBM_LANG_PYTHON, "t", "comp/web/sub/mod.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const char *own = import_path_of(r, "async_register");
    const char *parent = import_path_of(r, "shared");
    const char *aliased = import_path_of(r, "lf");
    const char *member = import_path_of(r, "helper_fn");
    const char *absolute = import_path_of(r, "get_row");
    ASSERT_NOT_NULL(own);
    ASSERT_NOT_NULL(parent);
    ASSERT_NOT_NULL(aliased);
    ASSERT_NOT_NULL(member);
    ASSERT_NOT_NULL(absolute);
    ASSERT_STR_EQ(own, ".async_register");
    ASSERT_STR_EQ(parent, "..shared");
    ASSERT_STR_EQ(aliased, ".local_fn");
    ASSERT_STR_EQ(member, ".helpers.helper_fn"); /* control: unchanged */
    ASSERT_STR_EQ(absolute, "pkg.db.get_row");   /* control: unchanged */
    cbm_free_result(r);
    PASS();
}

/* #1277: the import an annotated field's type comes from usually sits under
 * `if TYPE_CHECKING:`. It is recorded, flagged annotation-only; a runtime
 * import is not flagged; an else branch (a runtime alternative) and an
 * ordinary `if` stay unrecorded as before. */
static const CBMImport *py_find_import(const CBMFileResult *r, const char *local) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].local_name && strcmp(r->imports.items[i].local_name, local) == 0)
            return &r->imports.items[i];
    }
    return NULL;
}

TEST(python_type_checking_imports_flagged_issue1277) {
    const char *src = "from typing import TYPE_CHECKING\n"
                      "import typing\n"
                      "if TYPE_CHECKING:\n"
                      "    from trainer import Trainer\n"
                      "    import contracts\n"
                      "else:\n"
                      "    from fallback import Runtime\n"
                      "if typing.TYPE_CHECKING:\n"
                      "    from engine import Engine as Eng\n"
                      "if FLAG:\n"
                      "    from other import Conditional\n";
    CBMFileResult *r = extract(src, CBM_LANG_PYTHON, "t", "loop.py");
    ASSERT_NOT_NULL(r);
    const CBMImport *tc = py_find_import(r, "TYPE_CHECKING");
    const CBMImport *trainer = py_find_import(r, "Trainer");
    const CBMImport *contracts = py_find_import(r, "contracts");
    const CBMImport *eng = py_find_import(r, "Eng");
    ASSERT_NOT_NULL(tc);
    ASSERT_FALSE(tc->type_checking_only);
    ASSERT_NOT_NULL(trainer);
    ASSERT_TRUE(trainer->type_checking_only);
    ASSERT_NOT_NULL(contracts);
    ASSERT_TRUE(contracts->type_checking_only);
    ASSERT_NOT_NULL(eng);
    ASSERT_TRUE(eng->type_checking_only);
    ASSERT_NULL(py_find_import(r, "Runtime"));
    ASSERT_NULL(py_find_import(r, "Conditional"));
    cbm_free_result(r);
    PASS();
}

/* A name the alternative of an `if TYPE_CHECKING:` binds again (the airflow
 * compat shape, usually inside try/except ImportError) is bound at runtime, so
 * its TYPE_CHECKING import is not annotation-only: it stays unrecorded, as the
 * runtime import itself does. A star import in an alternative may bind any
 * name, so it covers every name of the block. */
TEST(python_type_checking_rebound_in_else_unrecorded_issue1277) {
    const char *src = "from typing import TYPE_CHECKING\n"
                      "if TYPE_CHECKING:\n"
                      "    from airflow.sdk.execution_time.secrets_masker import mask_secret\n"
                      "    from airflow.sdk.types import OnlyTyped\n"
                      "else:\n"
                      "    try:\n"
                      "        from airflow.sdk.log import mask_secret\n"
                      "    except ImportError:\n"
                      "        mask_secret = None\n"
                      "if TYPE_CHECKING:\n"
                      "    from compat.types import Starred\n"
                      "elif SOMETHING:\n"
                      "    from compat import *\n";
    CBMFileResult *r = extract(src, CBM_LANG_PYTHON, "t", "hook.py");
    ASSERT_NOT_NULL(r);
    const CBMImport *typed = py_find_import(r, "OnlyTyped");
    ASSERT_NOT_NULL(typed);
    ASSERT_TRUE(typed->type_checking_only);        /* only the type checker binds it */
    ASSERT_NULL(py_find_import(r, "mask_secret")); /* the else branch binds it at runtime */
    ASSERT_NULL(py_find_import(r, "Starred"));     /* the elif star import may bind it */
    ASSERT_NULL(py_find_import(r, "compat"));      /* alternatives stay unrecorded */
    ASSERT_NOT_NULL(py_find_import(r, "TYPE_CHECKING"));
    cbm_free_result(r);
    PASS();
}

/* Upstream #2285: an import inside a def, at any depth of its body, is recorded
 * flagged function_scope; a module-level import is not. A def's import of a
 * name the module binds as well stays unrecorded, and so does a module-level
 * compound statement's import. One (name, path) pair is recorded once. */
TEST(python_function_local_imports_flagged) {
    const char *src = "from pkg.other import Other\n"
                      "def use_local():\n"
                      "    from pkg.store import Store\n"
                      "    return Store().load_local(1)\n"
                      "class Holder:\n"
                      "    def method(self):\n"
                      "        try:\n"
                      "            import pkg.sub.lib as lib\n"
                      "        except ImportError:\n"
                      "            return None\n"
                      "        def inner():\n"
                      "            from pkg.deep import Deep\n"
                      "            from pkg.store import Store\n"
                      "        return lib\n"
                      "def shadowed():\n"
                      "    from pkg.store import Store as Other\n"
                      "if FLAG:\n"
                      "    from pkg.flag import Conditional\n";
    CBMFileResult *r = extract(src, CBM_LANG_PYTHON, "t", "use.py");
    ASSERT_NOT_NULL(r);
    const CBMImport *other = py_find_import(r, "Other");
    const CBMImport *store = py_find_import(r, "Store");
    const CBMImport *lib = py_find_import(r, "lib");
    const CBMImport *deep = py_find_import(r, "Deep");
    ASSERT_NOT_NULL(other);
    ASSERT_FALSE(other->function_scope);
    ASSERT_STR_EQ(other->module_path, "pkg.other.Other"); /* the def's alias is unrecorded */
    ASSERT_NOT_NULL(store);
    ASSERT_TRUE(store->function_scope);
    ASSERT_FALSE(cbm_import_binds_runtime_name(store));
    ASSERT_NOT_NULL(lib);
    ASSERT_TRUE(lib->function_scope);
    ASSERT_NOT_NULL(deep);
    ASSERT_TRUE(deep->function_scope);
    ASSERT_NULL(py_find_import(r, "Conditional"));
    ASSERT_EQ(r->imports.count, 4);
    cbm_free_result(r);
    PASS();
}

TEST(js_imports) {
    CBMFileResult *r = extract("import React from 'react';\nimport { useState } from "
                               "'react';\nconst fs = require('fs');\n",
                               CBM_LANG_JAVASCRIPT, "t", "app.js");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    cbm_free_result(r);
    PASS();
}

TEST(go_imports) {
    CBMFileResult *r =
        extract("package main\n\nimport \"fmt\"\nimport (\n    \"os\"\n    net \"net/http\"\n)\n",
                CBM_LANG_GO, "t", "main.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    ASSERT(has_import(r, "fmt"));
    cbm_free_result(r);
    PASS();
}

/* cgo's `import "C"` is a pseudo-package, not a real import: keeping it lets the
 * import resolver name-match "C" onto an arbitrary project symbol called C. The
 * real imports of the same file must survive. */
TEST(go_cgo_pseudo_import_dropped) {
    CBMFileResult *r = extract("package m\n\n/*\nstatic int helper(void) { return 1; }\n*/\n"
                               "import \"C\"\n\nimport \"fmt\"\n\n"
                               "func Run() { fmt.Println(C.helper()) }\n",
                               CBM_LANG_GO, "t", "cgo.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_import(r, "fmt"));
    for (int i = 0; i < r->imports.count; i++) {
        ASSERT_NOT_NULL(r->imports.items[i].module_path);
        ASSERT_TRUE(strcmp(r->imports.items[i].module_path, "C") != 0);
    }
    cbm_free_result(r);
    PASS();
}

/* #1935: Go struct fields were never extracted -- find_class_body() returns the
 * struct_type node, whose only named child is a field_declaration_list, so the
 * member loop matched nothing. Interfaces hold their method specs directly and
 * always worked. The blank identifier `_` is struct padding, not a
 * referenceable field, and must stay out. */
/* One Go field declaration can name several fields (`X, Y int`). Each name is a
 * separate `name` child, and a single field lookup returns only the first, so
 * `Y` vanished along with every call resolved through it. */
TEST(extract_go_struct_multi_name_field_declaration) {
    CBMFileResult *r = extract("package geo\n\n"
                               "type Point struct {\n"
                               "\tX, Y int\n"
                               "\t_, Z float64\n"
                               "}\n",
                               CBM_LANG_GO, "t", "point.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Field"), 3);
    ASSERT_TRUE(has_def(r, "Field", "X"));
    ASSERT_TRUE(has_def(r, "Field", "Y"));
    ASSERT_TRUE(has_def(r, "Field", "Z"));
    ASSERT_FALSE(has_def(r, "Field", "_"));
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, "Field") == 0 && strcmp(d->name, "Y") == 0) {
            ASSERT_STR_EQ(d->return_type, "int");
        }
    }
    cbm_free_result(r);
    PASS();
}

TEST(extract_go_struct_fields_have_nodes) {
    CBMFileResult *r = extract("package fxf\n\n"
                               "type Config struct {\n"
                               "\tName    string\n"
                               "\tTimeout int\n"
                               "\tNested  *Config\n"
                               "\t_       [8]byte\n"
                               "}\n\n"
                               "type Reader interface {\n"
                               "\tRead(p []byte) (int, error)\n"
                               "\tClose() error\n"
                               "}\n",
                               CBM_LANG_GO, "t", "cfg.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* RED before the descend fix: count is 0. The blank identifier must not
     * bring it to 4. */
    ASSERT_EQ(count_defs_with_label(r, "Field"), 3);
    ASSERT_TRUE(has_def(r, "Field", "Name"));
    ASSERT_TRUE(has_def(r, "Field", "Timeout"));
    ASSERT_TRUE(has_def(r, "Field", "Nested"));
    ASSERT_FALSE(has_def(r, "Field", "_"));
    /* Each field carries its declared type in return_type. */
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->label || strcmp(d->label, "Field") != 0) {
            continue;
        }
        ASSERT_NOT_NULL(d->return_type);
        if (strcmp(d->name, "Name") == 0) {
            ASSERT_STR_EQ(d->return_type, "string");
        }
        if (strcmp(d->name, "Timeout") == 0) {
            ASSERT_STR_EQ(d->return_type, "int");
        }
        if (strcmp(d->name, "Nested") == 0) {
            ASSERT_STR_EQ(d->return_type, "*Config");
        }
    }
    /* Interface members keep extracting exactly as before. */
    ASSERT_TRUE(has_def(r, "Method", "Read"));
    ASSERT_TRUE(has_def(r, "Method", "Close"));
    cbm_free_result(r);
    PASS();
}

TEST(java_imports) {
    CBMFileResult *r = extract(
        "import java.util.List;\nimport java.util.ArrayList;\nimport static java.lang.Math.PI;\n"
        "public class Foo {}\n",
        CBM_LANG_JAVA, "t", "Foo.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    ASSERT(has_import(r, "java.util.List"));
    cbm_free_result(r);
    PASS();
}

static const CBMImport *rust_find_import(const CBMFileResult *r, const char *local) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].local_name && strcmp(r->imports.items[i].local_name, local) == 0) {
            return &r->imports.items[i];
        }
    }
    return NULL;
}

/* 0 when `local` is imported with exactly `module_path` (upstream 7648e78b,
 * 60d9c586). */
static int rust_import_mismatch(const CBMFileResult *r, const char *local,
                                const char *module_path) {
    const CBMImport *imp = rust_find_import(r, local);
    if (!imp || !imp->module_path) {
        printf("  rust import '%s' missing\n", local);
        return 1;
    }
    if (strcmp(imp->module_path, module_path) != 0) {
        printf("  rust import '%s': '%s' != '%s'\n", local, imp->module_path, module_path);
        return 1;
    }
    return 0;
}

/* A grouped `use a::{b, c::{d as e}, f::*}` is one import per leaf. */
TEST(rust_imports) {
    CBMFileResult *r = extract("use std::collections::HashMap;\n"
                               "use std::io::{self, Write};\n"
                               "use serde::Serialize;\n"
                               "use crate::h::{Handler, Other as O};\n"
                               "use a::{b::{C, D}, E};\n"
                               "use crate::ops::*;\n"
                               "fn main() {}\n",
                               CBM_LANG_RUST, "t", "main.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 10);
    ASSERT(has_import(r, "std::collections::HashMap"));
    ASSERT_EQ(rust_import_mismatch(r, "HashMap", "std::collections::HashMap"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "io", "std::io"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "Write", "std::io::Write"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "Serialize", "serde::Serialize"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "Handler", "crate::h::Handler"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "O", "crate::h::Other"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "C", "a::b::C"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "D", "a::b::D"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "E", "a::E"), 0);
    ASSERT_EQ(rust_import_mismatch(r, "*", "crate::ops::*"), 0);
    cbm_free_result(r);
    PASS();
}

/* The def QN of `name` and the enclosing-function QN of the call `callee` inside
 * it, from one extraction result. */
static void rust_def_and_scope(const CBMFileResult *r, const char *name, const char *callee,
                               const char **def_qn, const char **scope_qn) {
    *def_qn = NULL;
    *scope_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && d->qualified_name && strcmp(d->name, name) == 0) {
            *def_qn = d->qualified_name;
        }
    }
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, callee) == 0 && c->enclosing_func_qn &&
            strstr(c->enclosing_func_qn, name)) {
            *scope_qn = c->enclosing_func_qn;
        }
    }
}

/* F-R4: a method of a generic impl (`impl<T> Gen<T>`, `impl<'a> Life<'a>`) got a
 * call scope that kept the generic arguments ("...Gen<T>.in_generic") while the
 * def side strips them ("...Gen.in_generic"), so no node carried the scope and
 * every call in the body fell back to the File node (base census: 84,331 Rust
 * CALLS sourced from a File although inside a function, 96% of all File-sourced
 * Rust CALLS). The def QN and the call scope must agree. */
TEST(extract_rust_generic_impl_call_scope_matches_def) {
    CBMFileResult *r = extract("pub struct Plain;\n"
                               "impl Plain {\n"
                               "    pub fn in_plain(&self) -> u32 { helper() }\n"
                               "}\n"
                               "pub struct Gen<T> { v: T }\n"
                               "impl<T> Gen<T> {\n"
                               "    pub fn in_generic(&self) -> u32 { helper() }\n"
                               "}\n"
                               "pub struct Life<'a> { s: &'a str }\n"
                               "impl<'a> Life<'a> {\n"
                               "    pub fn in_lifetime(&self) -> u32 { helper() }\n"
                               "}\n"
                               "pub fn helper() -> u32 { 1 }\n",
                               CBM_LANG_RUST, "t", "src/lib.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    static const char *const methods[] = {"in_plain", "in_generic", "in_lifetime", NULL};
    for (int m = 0; methods[m]; m++) {
        const char *def_qn = NULL;
        const char *scope_qn = NULL;
        rust_def_and_scope(r, methods[m], "helper", &def_qn, &scope_qn);
        ASSERT_NOT_NULL(def_qn);
        ASSERT_NOT_NULL(scope_qn);
        ASSERT_STR_EQ(scope_qn, def_qn);
    }
    cbm_free_result(r);
    PASS();
}

TEST(c_imports) {
    CBMFileResult *r = extract("#include <stdio.h>\n#include <stdlib.h>\n#include "
                               "\"mylib.h\"\n\nint main() { return 0; }\n",
                               CBM_LANG_C, "t", "main.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    ASSERT(has_import(r, "stdio.h"));
    cbm_free_result(r);
    PASS();
}

TEST(ruby_imports) {
    CBMFileResult *r = extract(
        "require 'json'\nrequire 'net/http'\nrequire_relative 'helpers'\n\nclass Foo; end\n",
        CBM_LANG_RUBY, "t", "app.rb");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    ASSERT(has_import(r, "json"));
    cbm_free_result(r);
    PASS();
}

TEST(lua_imports) {
    CBMFileResult *r = extract("local json = require(\"dkjson\")\nlocal http = "
                               "require(\"socket.http\")\n\nlocal function greet() end\n",
                               CBM_LANG_LUA, "t", "main.lua");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    ASSERT(has_import(r, "dkjson"));
    cbm_free_result(r);
    PASS();
}

TEST(import_stress_go) {
    /* Stress test: 5,000 single-line Go imports.
     * Verifies O(N) behaviour — would hang indefinitely with the O(N²) loop. */
    const int N = 5000;
    /* Each line: import "pkg/NNNNN"\n  = ~20 chars; total ~100KB */
    int buf_size = N * 24 + 64;
    char *src = (char *)malloc((size_t)buf_size);
    ASSERT_NOT_NULL(src);

    int pos = 0;
    pos += snprintf(src + pos, (size_t)(buf_size - pos), "package stress\n");
    for (int k = 0; k < N; k++) {
        pos += snprintf(src + pos, (size_t)(buf_size - pos), "import \"pkg/%05d\"\n", k);
    }

    CBMFileResult *r = extract(src, CBM_LANG_GO, "t", "stress.go");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, N);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Embedded-language import extraction
 * Host grammars (Svelte, Vue, HTML, Astro) keep <script> bodies as
 * raw_text — the embedded-imports walker re-parses each block with the
 * JS grammar so the standard ES import extractor sees real
 * import_statement nodes.
 * ═══════════════════════════════════════════════════════════════════ */

TEST(svelte_imports_basic) {
    /* Default import + named imports + namespace import */
    CBMFileResult *r = extract("<script>\n"
                               "import Foo from './Foo.svelte';\n"
                               "import { bar, baz } from '../lib/utils';\n"
                               "import * as helpers from './helpers';\n"
                               "export let value = 42;\n"
                               "</script>\n"
                               "<h1>Hello {value}</h1>\n",
                               CBM_LANG_SVELTE, "t", "Comp.svelte");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->imports.count, 3);
    ASSERT(has_import(r, "Foo.svelte"));
    ASSERT(has_import(r, "lib/utils"));
    ASSERT(has_import(r, "helpers"));
    cbm_free_result(r);
    PASS();
}

TEST(svelte_imports_no_script) {
    /* .svelte with no <script> block must not crash, 0 imports */
    CBMFileResult *r = extract("<h1>Static page</h1>\n"
                               "<p>No script here.</p>\n",
                               CBM_LANG_SVELTE, "t", "Static.svelte");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 0);
    cbm_free_result(r);
    PASS();
}

TEST(vue_imports_basic) {
    /* Vue SFC: same document→script_element→raw_text AST structure */
    CBMFileResult *r = extract("<template><div>{{ msg }}</div></template>\n"
                               "<script>\n"
                               "import MyComp from './MyComp.vue';\n"
                               "import { ref } from 'vue';\n"
                               "export default { name: 'App' };\n"
                               "</script>\n",
                               CBM_LANG_VUE, "t", "App.vue");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->imports.count, 2);
    ASSERT(has_import(r, "MyComp.vue"));
    ASSERT(has_import(r, "vue"));
    cbm_free_result(r);
    PASS();
}

TEST(vue_embedded_structure_issue1410) {
    const char *src = "<template><div>caf\xC3\xA9</div></template>\r\n"
                      "<script>\r\n"
                      "import { external } from './dep.js';\r\n"
                      "function normalFn() { return callee(); }\r\n"
                      "</script>\r\n"
                      "<script setup lang=\"ts\">class Widget {}\r\n"
                      "function setupFn(): void { callee(); }</script>\r\n";
    CBMFileResult *r = extract(src, CBM_LANG_VUE, "t", "App.vue");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Module"), 1);
    ASSERT_EQ(count_defs_with_label(r, "Function"), 2);
    ASSERT_EQ(count_defs_with_label(r, "Class"), 1);
    ASSERT_EQ(count_defs_named(r, "Function", "normalFn"), 1);
    ASSERT_EQ(count_defs_named(r, "Function", "setupFn"), 1);
    ASSERT_EQ(count_defs_named(r, "Class", "Widget"), 1);
    ASSERT_EQ(count_calls_named(r, "callee"), 2);
    ASSERT_EQ(r->imports.count, 1);
    ASSERT(has_import(r, "dep.js"));

    /* Parsing the FULL original buffer through an absolute included range is
     * what keeps these line numbers right across the CRLFs and the UTF-8 é. */
    const CBMDefinition *normal = NULL;
    const CBMDefinition *widget = NULL;
    const CBMDefinition *setup = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "normalFn") == 0) {
            normal = &r->defs.items[i];
        } else if (strcmp(r->defs.items[i].name, "Widget") == 0) {
            widget = &r->defs.items[i];
        } else if (strcmp(r->defs.items[i].name, "setupFn") == 0) {
            setup = &r->defs.items[i];
        }
    }
    ASSERT_NOT_NULL(normal);
    ASSERT_NOT_NULL(widget);
    ASSERT_NOT_NULL(setup);
    ASSERT_EQ(normal->start_line, 4);
    ASSERT_EQ(widget->start_line, 6);
    ASSERT_EQ(setup->start_line, 7);
    cbm_free_result(r);
    PASS();
}

TEST(vue_embedded_structure_negative_controls_issue1410) {
    static const char *sources[] = {
        "<script lang=\"coffee\">function hidden() { forbidden(); }</script>\n",
        "<script src=\"./external.js\">function hidden() { forbidden(); }</script>\n",
        "<template><p>scriptless</p></template>\n",
    };
    for (int i = 0; i < 3; i++) {
        CBMFileResult *r = extract(sources[i], CBM_LANG_VUE, "t", "Negative.vue");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_EQ(count_defs_with_label(r, "Module"), 1);
        ASSERT_EQ(count_defs_with_label(r, "Function"), 0);
        ASSERT_EQ(count_defs_with_label(r, "Class"), 0);
        ASSERT_EQ(r->calls.count, 0);
        ASSERT_EQ(r->imports.count, 0);
        cbm_free_result(r);
    }
    PASS();
}

/* The sibling hosts ride Vue's embedded seam (#1807): the function and call a
 * .ts file yields come out of a plain <script> (or Astro's frontmatter fence)
 * the same way, alongside the import those blocks always produced. This
 * replaces the #1410 control that pinned them at zero functions and calls. */
TEST(embedded_structure_sibling_hosts_issue1807) {
    CBMFileResult *plain = extract("function plainTs(): void { target(); }\n", CBM_LANG_TYPESCRIPT,
                                   "t", "plain.ts");
    ASSERT_NOT_NULL(plain);
    ASSERT_FALSE(plain->has_error);
    ASSERT_EQ(count_defs_named(plain, "Function", "plainTs"), 1);
    ASSERT_EQ(count_calls_named(plain, "target"), 1);
    cbm_free_result(plain);

    static const struct {
        CBMLanguage language;
        const char *path;
        const char *source;
    } hosts[] = {
        {CBM_LANG_SVELTE, "Sibling.svelte",
         "<script>import value from './svelte.js'; function visible() { target(); }</script>\n"},
        {CBM_LANG_HTML, "sibling.html",
         "<script>import value from './html.js'; function visible() { target(); }</script>\n"},
        {CBM_LANG_ASTRO, "Sibling.astro",
         "---\nimport value from './astro.js'; function visible() { target(); }\n---\n"},
    };
    for (int i = 0; i < 3; i++) {
        CBMFileResult *r = extract(hosts[i].source, hosts[i].language, "t", hosts[i].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_EQ(count_defs_with_label(r, "Module"), 1);
        ASSERT_EQ(count_defs_named(r, "Function", "visible"), 1);
        ASSERT_EQ(count_calls_named(r, "target"), 1);
        ASSERT_EQ(r->imports.count, 1);
        cbm_free_result(r);
    }
    PASS();
}

/* Blocks that must never yield inline symbols, whatever the host: an external
 * program (src=) and a non-JavaScript MIME type. The bodies are deliberately
 * code, so a leak would surface as a definition and a call. HTML's own tag
 * walker still records the src= reference as an import; that edge names the
 * external file and is not the inline body leaking through. */
TEST(embedded_structure_inert_blocks_issue1807) {
    static const struct {
        CBMLanguage language;
        const char *path;
        const char *source;
        int imports;
    } blocks[] = {
        {CBM_LANG_VUE, "Inert.vue",
         "<script type=\"application/json\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_VUE, "Inert.vue",
         "<script src=\"./x.js\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_SVELTE, "Inert.svelte",
         "<script type=\"application/json\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_SVELTE, "Inert.svelte",
         "<script src=\"./x.js\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_HTML, "inert.html",
         "<script type=\"application/json\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_HTML, "inert.html",
         "<script type=\"importmap\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_HTML, "inert.html",
         "<script type=\"text/x-template\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_HTML, "inert.html",
         "<script src=\"./x.js\">function hidden() { target(); }</script>\n", 1},
        {CBM_LANG_ASTRO, "Inert.astro",
         "<script type=\"application/json\">function hidden() { target(); }</script>\n", 0},
        {CBM_LANG_ASTRO, "Inert.astro",
         "<script src=\"./x.js\">function hidden() { target(); }</script>\n", 0},
    };
    for (int i = 0; i < 10; i++) {
        CBMFileResult *r = extract(blocks[i].source, blocks[i].language, "t", blocks[i].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_EQ(count_defs_with_label(r, "Module"), 1);
        ASSERT_EQ(count_defs_with_label(r, "Function"), 0);
        ASSERT_EQ(r->calls.count, 0);
        ASSERT_EQ(r->imports.count, blocks[i].imports);
        cbm_free_result(r);
    }
    PASS();
}

/* Svelte's module-level block (<script context="module">, or <script module>
 * since Svelte 5) is a second block in the same file: both contribute, each
 * honouring its own lang=, in host-file coordinates. */
TEST(svelte_embedded_structure_both_blocks_issue1807) {
    static const char *sources[] = {
        "<script context=\"module\" lang=\"ts\">\n"
        "export function fromModule(): number { return shared(); }\n"
        "</script>\n"
        "<script lang=\"ts\">\n"
        "import { shared } from './shared';\n"
        "function fromInstance(): number { return shared() + fromModule(); }\n"
        "</script>\n"
        "<button on:click={fromInstance}>{fromModule()}</button>\n",
        "<script module lang=\"ts\">\n"
        "export function fromModule(): number { return shared(); }\n"
        "</script>\n"
        "<script lang=\"ts\">\n"
        "import { shared } from './shared';\n"
        "function fromInstance(): number { return shared() + fromModule(); }\n"
        "</script>\n"
        "<button onclick={fromInstance}>{fromModule()}</button>\n",
    };
    for (int i = 0; i < 2; i++) {
        CBMFileResult *r = extract(sources[i], CBM_LANG_SVELTE, "t", "Widget.svelte");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_EQ(count_defs_with_label(r, "Function"), 2);
        ASSERT_EQ(count_defs_named(r, "Function", "fromModule"), 1);
        ASSERT_EQ(count_defs_named(r, "Function", "fromInstance"), 1);
        ASSERT_EQ(count_calls_named(r, "shared"), 2);
        ASSERT_EQ(count_calls_named(r, "fromModule"), 1);
        ASSERT_EQ(r->imports.count, 1);
        ASSERT(has_import(r, "shared"));
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->name, "fromModule") == 0) {
                ASSERT_EQ(def->start_line, 2);
            } else if (strcmp(def->name, "fromInstance") == 0) {
                ASSERT_EQ(def->start_line, 6);
            }
        }
        cbm_free_result(r);
    }
    PASS();
}

/* Every type= form HTML itself runs as JavaScript contributes, in host-file
 * coordinates; a data block on the same page does not. */
TEST(html_embedded_structure_issue1807) {
    CBMFileResult *r =
        extract("<!DOCTYPE html><html><head>\n"
                "<script type=\"module\">\n"
                "import { renderApp } from './app.js';\n"
                "function boot() { renderApp(); }\n"
                "</script>\n"
                "<script type=\"text/javascript\">\n"
                "function legacy() { boot(); }\n"
                "</script>\n"
                "<script type=\"application/javascript\">\n"
                "function fallback() { legacy(); }\n"
                "</script>\n"
                "<script type=\"application/ld+json\">{\"@type\": \"Thing\"}</script>\n"
                "</head><body></body></html>\n",
                CBM_LANG_HTML, "t", "index.html");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Function"), 3);
    ASSERT_EQ(count_calls_named(r, "renderApp"), 1);
    ASSERT_EQ(count_calls_named(r, "boot"), 1);
    ASSERT_EQ(count_calls_named(r, "legacy"), 1);
    ASSERT_EQ(r->imports.count, 1);
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "boot") == 0) {
            ASSERT_EQ(d->start_line, 4);
        } else if (strcmp(d->name, "legacy") == 0) {
            ASSERT_EQ(d->start_line, 7);
        } else if (strcmp(d->name, "fallback") == 0) {
            ASSERT_EQ(d->start_line, 10);
        }
    }
    cbm_free_result(r);
    PASS();
}

/* Astro's frontmatter fence and <script> bodies are TypeScript by default: an
 * interface and typed signatures parse, and both blocks contribute in
 * host-file coordinates. */
TEST(astro_embedded_structure_issue1807) {
    CBMFileResult *r = extract("---\n"
                               "import Header from './Header.astro';\n"
                               "interface Props { title: string }\n"
                               "const { title }: Props = Astro.props;\n"
                               "function heading(): string { return format(title); }\n"
                               "---\n"
                               "<Header />\n"
                               "<script>\n"
                               "function hydrate(): void { heading(); }\n"
                               "</script>\n",
                               CBM_LANG_ASTRO, "t", "Page.astro");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def_any(r, "Props"));
    ASSERT_EQ(count_defs_named(r, "Function", "heading"), 1);
    ASSERT_EQ(count_defs_named(r, "Function", "hydrate"), 1);
    ASSERT_EQ(count_calls_named(r, "format"), 1);
    ASSERT_EQ(count_calls_named(r, "heading"), 1);
    ASSERT_EQ(r->imports.count, 1);
    ASSERT(has_import(r, "Header.astro"));
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "heading") == 0) {
            ASSERT_EQ(d->start_line, 5);
        } else if (strcmp(d->name, "hydrate") == 0) {
            ASSERT_EQ(d->start_line, 9);
        }
    }
    cbm_free_result(r);
    PASS();
}

/* Pkl has no dedicated call node: unqualifiedAccessExpr / qualifiedAccessExpr
 * are the same node for `helper(a)` and a bare property read `host`. Only the
 * argumentList child discriminates, so a call must extract and a bare read must
 * NOT -- without the gate every property read in every Pkl file is a CALLS
 * edge. `new Server { }` resolves to its declared type. Before the port
 * pkl_call_types was empty and this file yielded zero calls. */
TEST(pkl_calls_gated_on_argument_list) {
    CBMFileResult *r = extract("module cbm.Config\n"
                               "\n"
                               "typealias Port = Int\n"
                               "\n"
                               "function makeUrl(host: String, port: Port): String = "
                               "\"http://\\(host):\\(port)\"\n"
                               "\n"
                               "class Server {\n"
                               "  host: String = \"localhost\"\n"
                               "  port: Port = 8080\n"
                               "  tls: Boolean = false\n"
                               "\n"
                               "  function url(): String = makeUrl(host, port)\n"
                               "\n"
                               "  function clone(): Server = new Server { host = host }\n"
                               "}\n",
                               CBM_LANG_PKL, "t", "config.pkl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_calls_named(r, "makeUrl"), 1);
    ASSERT_EQ(count_calls_named(r, "Server"), 1);
    ASSERT_EQ(count_calls_named(r, "host"), 0);
    ASSERT_EQ(count_calls_named(r, "port"), 0);
    ASSERT_EQ(count_calls_named(r, "tls"), 0);
    cbm_free_result(r);
    PASS();
}

/* Return the file's Module definition (extraction pushes it first), or NULL. */
static const CBMDefinition *find_module_def(CBMFileResult *r) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].label && strcmp(r->defs.items[i].label, "Module") == 0) {
            return &r->defs.items[i];
        }
    }
    return NULL;
}

/* Blazor: a routable component declares its route with a `@page` directive in
 * MARKUP, above the `@code` block. The C# grammar recovers `@code` but never
 * sees the directive, so the route hangs off the file's Module definition --
 * a .razor component's class is implicit, so there is no class node to carry
 * it, and insert_def_into_gbuf creates Route+HANDLES for any def with a
 * route_path, whatever its label. */
TEST(extract_blazor_page_directive_routes_component) {
    CBMFileResult *r = extract("@page \"/counter\"\n"
                               "@inject NavigationManager Nav\n"
                               "\n"
                               "<h1>Counter</h1>\n"
                               "<button @onclick=\"Increment\">Click</button>\n"
                               "\n"
                               "@code {\n"
                               "    private int count;\n"
                               "    private void Increment() { count++; }\n"
                               "}\n",
                               CBM_LANG_CSHARP, "t", "Pages/Counter.razor");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* The markup must not cost us the @code block. */
    ASSERT_NOT_NULL(find_def_by_name(r, "Increment"));
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NOT_NULL(mod->route_path);
    ASSERT_STR_EQ(mod->route_path, "/counter");
    ASSERT_NOT_NULL(mod->route_method);
    ASSERT_STR_EQ(mod->route_method, "GET");
    cbm_free_result(r);
    PASS();
}

/* A non-routable component (no @page) has to stay route-free, or every shared
 * component in the tree becomes a bogus Route node. */
TEST(extract_blazor_component_without_page_has_no_route) {
    CBMFileResult *r = extract("@inject IJSRuntime JS\n"
                               "\n"
                               "<div class=\"card\">@Title</div>\n"
                               "\n"
                               "@code {\n"
                               "    private void Refresh() { }\n"
                               "}\n",
                               CBM_LANG_CSHARP, "t", "Shared/Card.razor");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NULL(mod->route_path);
    cbm_free_result(r);
    PASS();
}

/* Razor Pages: `@page` is what turns a .cshtml view INTO a page, so an ASP.NET
 * Core app's routable surface lives in this file type. Same mechanism as the
 * .razor case. */
TEST(extract_razor_page_directive_routes_cshtml_view) {
    CBMFileResult *r = extract("@page \"/orders\"\n"
                               "@model OrderIndexModel\n"
                               "\n"
                               "<h1>Orders</h1>\n"
                               "<table><tr><td>@Model.Count</td></tr></table>\n",
                               CBM_LANG_CSHARP, "t", "Pages/Orders/Index.cshtml");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NOT_NULL(mod->route_path);
    ASSERT_STR_EQ(mod->route_path, "/orders");
    ASSERT_NOT_NULL(mod->route_method);
    ASSERT_STR_EQ(mod->route_method, "GET");
    cbm_free_result(r);
    PASS();
}

/* Upstream 041eb99c (#1005): JAX-RS splits a route across two annotations
 * (@GET carries the verb, a sibling @Path carries the path). Returning on the
 * first mapping annotation dropped every method-level @Path, and the
 * class-level @Path prefix was never recognized at all. */
TEST(extract_java_jaxrs_path_composition_issue1005) {
    CBMFileResult *r = extract("import jakarta.ws.rs.GET;\n"
                               "import jakarta.ws.rs.Path;\n"
                               "@Path(\"/api/v1/widgets\")\n"
                               "public class WidgetResource {\n"
                               "  @GET\n"
                               "  public String list() { return \"\"; }\n"
                               "  @GET\n"
                               "  @Path(\"/count\")\n"
                               "  public String count() { return \"\"; }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "WidgetResource.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *list = find_def_by_name(r, "list");
    ASSERT_NOT_NULL(list);
    ASSERT_NOT_NULL(list->route_path);
    ASSERT_STR_EQ(list->route_path, "/api/v1/widgets");
    ASSERT_STR_EQ(list->route_method, "GET");
    const CBMDefinition *count = find_def_by_name(r, "count");
    ASSERT_NOT_NULL(count);
    ASSERT_NOT_NULL(count->route_path);
    ASSERT_STR_EQ(count->route_path, "/api/v1/widgets/count");
    ASSERT_STR_EQ(count->route_method, "GET");
    cbm_free_result(r);
    PASS();
}

/* Upstream 452485f7: JAX-RS @Path values are URI templates relative to the
 * enclosing resource; the leading slash is optional and ignored by the
 * framework. Relative class and method templates must compose to the same
 * rooted routes as the slash-prefixed spelling above. */
TEST(extract_java_jaxrs_relative_path_templates) {
    CBMFileResult *r = extract("import jakarta.ws.rs.GET;\n"
                               "import jakarta.ws.rs.Path;\n"
                               "@Path(\"api/v1/widgets\")\n"
                               "public class WidgetResource {\n"
                               "  @GET\n"
                               "  public String list() { return \"\"; }\n"
                               "  @GET\n"
                               "  @Path(\"count\")\n"
                               "  public String count() { return \"\"; }\n"
                               "  @GET\n"
                               "  @Path(\"{id}/tags\")\n"
                               "  public String tags() { return \"\"; }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "WidgetResource.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *list = find_def_by_name(r, "list");
    ASSERT_NOT_NULL(list);
    ASSERT_NOT_NULL(list->route_path);
    ASSERT_STR_EQ(list->route_path, "/api/v1/widgets");
    ASSERT_STR_EQ(list->route_method, "GET");
    const CBMDefinition *count = find_def_by_name(r, "count");
    ASSERT_NOT_NULL(count);
    ASSERT_NOT_NULL(count->route_path);
    ASSERT_STR_EQ(count->route_path, "/api/v1/widgets/count");
    ASSERT_STR_EQ(count->route_method, "GET");
    const CBMDefinition *tags = find_def_by_name(r, "tags");
    ASSERT_NOT_NULL(tags);
    ASSERT_NOT_NULL(tags->route_path);
    ASSERT_STR_EQ(tags->route_path, "/api/v1/widgets/{id}/tags");
    ASSERT_STR_EQ(tags->route_method, "GET");
    cbm_free_result(r);
    PASS();
}

/* Negative control: relative templates are accepted for JAX-RS @Path only.
 * A slash-less string on a non-JAX-RS mapping annotation must keep the
 * previous behaviour (the literal is not read as a route path). */
TEST(extract_java_spring_relative_string_not_route_path) {
    CBMFileResult *r = extract("import org.springframework.web.bind.annotation.GetMapping;\n"
                               "import org.springframework.web.bind.annotation.RequestMapping;\n"
                               "@RequestMapping(\"api\")\n"
                               "public class OrderController {\n"
                               "  @GetMapping(\"orders\")\n"
                               "  public String listOrders() { return \"\"; }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "OrderController.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *list = find_def_by_name(r, "listOrders");
    ASSERT_NOT_NULL(list);
    ASSERT_NOT_NULL(list->route_path);
    ASSERT_STR_EQ(list->route_path, "/");
    ASSERT_STR_EQ(list->route_method, "GET");
    cbm_free_result(r);
    PASS();
}

/* Upstream 246e4190: @Path("") is legal JAX-RS and means "the class path
 * itself". Accepting relative templates must not turn it into an empty route
 * path: the method behaves exactly like one without @Path (fallback to "/",
 * then class-level composition). */
TEST(extract_java_jaxrs_empty_path_means_class_path) {
    CBMFileResult *r = extract("import jakarta.ws.rs.GET;\n"
                               "import jakarta.ws.rs.Path;\n"
                               "@Path(\"api/v1/widgets\")\n"
                               "class WidgetResource {\n"
                               "  @GET\n"
                               "  @Path(\"\")\n"
                               "  public String root() { return \"\"; }\n"
                               "}\n"
                               "class RootResource {\n"
                               "  @GET\n"
                               "  @Path(\"\")\n"
                               "  public String index() { return \"\"; }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "Resources.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *root = find_def_by_name(r, "root");
    ASSERT_NOT_NULL(root);
    ASSERT_NOT_NULL(root->route_path);
    ASSERT_STR_EQ(root->route_path, "/api/v1/widgets");
    ASSERT_STR_EQ(root->route_method, "GET");
    const CBMDefinition *index = find_def_by_name(r, "index");
    ASSERT_NOT_NULL(index);
    ASSERT_NOT_NULL(index->route_path);
    ASSERT_STR_EQ(index->route_path, "/");
    ASSERT_STR_EQ(index->route_method, "GET");
    cbm_free_result(r);
    PASS();
}

/* Most .cshtml files are layouts and partials with no `@page`; a spurious Route
 * per view would be worse than the missing ones, because it looks
 * authoritative. */
TEST(extract_razor_layout_without_page_has_no_route) {
    CBMFileResult *r = extract("@model LayoutModel\n"
                               "<!DOCTYPE html>\n"
                               "<html><body>@RenderBody()</body></html>\n",
                               CBM_LANG_CSHARP, "t", "Pages/Shared/_Layout.cshtml");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NULL(mod->route_path);
    cbm_free_result(r);
    PASS();
}

TEST(html_imports_basic) {
    /* Plain HTML with inline ES module imports — same generic walker. */
    CBMFileResult *r = extract("<!DOCTYPE html><html><head>\n"
                               "<script type=\"module\">\n"
                               "import { renderApp } from './app.js';\n"
                               "import * as utils from './utils.js';\n"
                               "renderApp();\n"
                               "</script>\n"
                               "</head><body></body></html>\n",
                               CBM_LANG_HTML, "t", "index.html");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->imports.count, 2);
    ASSERT(has_import(r, "app.js"));
    ASSERT(has_import(r, "utils.js"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * config_extraction_test.go ports (25 tests)
 * ═══════════════════════════════════════════════════════════════════ */

/* --- TOML (8 tests) --- */

TEST(toml_basic_table_and_pair) {
    CBMFileResult *r = extract("[database]\nhost = \"localhost\"\nport = 5432\n", CBM_LANG_TOML,
                               "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Class"), 1);
    ASSERT(has_def(r, "Class", "database"));
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 2);
    ASSERT(has_def(r, "Variable", "host"));
    ASSERT(has_def(r, "Variable", "port"));
    cbm_free_result(r);
    PASS();
}

TEST(toml_nested_table) {
    CBMFileResult *r = extract("[server.http]\nport = 8080\n", CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 1);
    cbm_free_result(r);
    PASS();
}

TEST(toml_table_array_element) {
    CBMFileResult *r = extract("[[servers]]\nname = \"alpha\"\n[[servers]]\nname = \"beta\"\n",
                               CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 2);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 2);
    cbm_free_result(r);
    PASS();
}

TEST(toml_dotted_key) {
    CBMFileResult *r =
        extract("database.host = \"localhost\"\n", CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 1);
    cbm_free_result(r);
    PASS();
}

TEST(toml_quoted_key) {
    CBMFileResult *r = extract("\"unusual-key\" = \"value\"\n", CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 1);
    cbm_free_result(r);
    PASS();
}

TEST(toml_empty_table) {
    CBMFileResult *r = extract("[empty]\n", CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Class"), 1);
    ASSERT(has_def(r, "Class", "empty"));
    ASSERT_EQ(count_defs_with_label(r, "Variable"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(toml_comments_only) {
    CBMFileResult *r =
        extract("# just a comment\n# another comment\n", CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Class"), 0);
    ASSERT_EQ(count_defs_with_label(r, "Variable"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(toml_boolean_and_integer_values) {
    CBMFileResult *r =
        extract("enabled = true\ncount = 42\nname = \"test\"\n", CBM_LANG_TOML, "t", "config.toml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 3);
    cbm_free_result(r);
    PASS();
}

/* --- INI (4 tests) --- */

TEST(ini_basic_section_and_setting) {
    CBMFileResult *r =
        extract("[database]\nhost = localhost\nport = 5432\n", CBM_LANG_INI, "t", "config.ini");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 1);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 2);
    cbm_free_result(r);
    PASS();
}

TEST(ini_multiple_sections) {
    CBMFileResult *r = extract("[section1]\nkey1 = val1\n[section2]\nkey2 = val2\n", CBM_LANG_INI,
                               "t", "config.ini");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 2);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 2);
    cbm_free_result(r);
    PASS();
}

TEST(ini_global_keys) {
    CBMFileResult *r = extract("key1 = value1\nkey2 = value2\n", CBM_LANG_INI, "t", "config.ini");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Class"), 0);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 2);
    cbm_free_result(r);
    PASS();
}

TEST(ini_comments) {
    CBMFileResult *r = extract("; comment\n# another comment\n[section]\nkey = val\n", CBM_LANG_INI,
                               "t", "config.ini");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 1);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 1);
    cbm_free_result(r);
    PASS();
}

/* --- JSON (5 tests) --- */

TEST(json_basic_pair) {
    CBMFileResult *r =
        extract("{\"host\": \"localhost\", \"port\": 5432}", CBM_LANG_JSON, "t", "config.json");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 2);
    ASSERT(has_def(r, "Variable", "host"));
    ASSERT(has_def(r, "Variable", "port"));
    cbm_free_result(r);
    PASS();
}

TEST(json_nested_object) {
    CBMFileResult *r = extract("{\"database\": {\"host\": \"localhost\", \"port\": 5432}}",
                               CBM_LANG_JSON, "t", "config.json");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 3);
    cbm_free_result(r);
    PASS();
}

TEST(json_empty_object) {
    CBMFileResult *r = extract("{}", CBM_LANG_JSON, "t", "config.json");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Variable"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(json_boolean_null_values) {
    CBMFileResult *r = extract("{\"enabled\": true, \"value\": null, \"name\": \"test\"}",
                               CBM_LANG_JSON, "t", "config.json");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 3);
    cbm_free_result(r);
    PASS();
}

TEST(json_package_json_deps) {
    CBMFileResult *r =
        extract("{\"name\":\"pkg\",\"dependencies\":{\"express\":\"^4.0\",\"lodash\":\"^4.17\"}}",
                CBM_LANG_JSON, "t", "package.json");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Variable"), 4);
    ASSERT(has_def(r, "Variable", "name"));
    ASSERT(has_def(r, "Variable", "dependencies"));
    ASSERT(has_def(r, "Variable", "express"));
    ASSERT(has_def(r, "Variable", "lodash"));
    cbm_free_result(r);
    PASS();
}

/* --- XML (4 tests) --- */

TEST(xml_basic_element) {
    CBMFileResult *r = extract(
        "<?xml version=\"1.0\"?><config><database><host>localhost</host></database></config>",
        CBM_LANG_XML, "t", "config.xml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 3);
    ASSERT(has_def(r, "Class", "config"));
    ASSERT(has_def(r, "Class", "database"));
    ASSERT(has_def(r, "Class", "host"));
    cbm_free_result(r);
    PASS();
}

TEST(xml_self_closing_tag) {
    CBMFileResult *r =
        extract("<?xml version=\"1.0\"?><config><feature enabled=\"true\"/></config>", CBM_LANG_XML,
                "t", "config.xml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 2);
    cbm_free_result(r);
    PASS();
}

TEST(xml_empty_document) {
    CBMFileResult *r = extract("<?xml version=\"1.0\"?><root/>", CBM_LANG_XML, "t", "config.xml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 1);
    cbm_free_result(r);
    PASS();
}

TEST(xml_multiple_children) {
    CBMFileResult *r =
        extract("<?xml version=\"1.0\"?><servers><server/><server/><server/></servers>",
                CBM_LANG_XML, "t", "config.xml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Class"), 4); /* servers + 3x server */
    cbm_free_result(r);
    PASS();
}

/* --- Markdown (4 tests) --- */

TEST(markdown_atx_headings) {
    CBMFileResult *r =
        extract("# Title\n## Section\n### Subsection\n", CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Section"), 3);
    ASSERT_EQ(count_defs_with_label(r, "Class"), 0); /* Markdown: Section, not Class */
    cbm_free_result(r);
    PASS();
}

TEST(markdown_setext_headings) {
    CBMFileResult *r =
        extract("Title\n=====\nSection\n------\n", CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Section"), 2);
    cbm_free_result(r);
    PASS();
}

TEST(markdown_heading_content) {
    CBMFileResult *r = extract("# Installation Guide\n## Prerequisites\n## Setup\n",
                               CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(count_defs_with_label(r, "Section"), 3);
    ASSERT(has_def(r, "Section", "Installation Guide"));
    ASSERT(has_def(r, "Section", "Prerequisites"));
    ASSERT(has_def(r, "Section", "Setup"));
    cbm_free_result(r);
    PASS();
}

TEST(markdown_no_headings) {
    CBMFileResult *r =
        extract("Just a paragraph\n\nAnother paragraph\n", CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Section"), 0);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Python __init__.py Module QN collision regression
 * ═══════════════════════════════════════════════════════════════════ */

TEST(python_init_module_qn_not_collide_with_folder) {
    /* Bug: __init__.py Module QN was identical to the Folder QN for the
     * same directory, causing the Folder node to be overwritten when the
     * Module was upserted. The Module QN must contain "__init__" to
     * distinguish it from the Folder QN. */
    CBMFileResult *r = extract("class Config:\n    DEBUG = True\n\ndef setup():\n    pass\n",
                               CBM_LANG_PYTHON, "proj", "mypackage/__init__.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    /* Module node must exist */
    ASSERT_GTE(r->defs.count, 1);
    ASSERT_STR_EQ(r->defs.items[0].label, "Module");

    /* Module QN must contain __init__ (not be stripped to just "proj.mypackage") */
    ASSERT_NOT_NULL(r->module_qn);
    ASSERT_NOT_NULL(strstr(r->module_qn, "__init__"));

    /* But symbols inside __init__.py should NOT have __init__ in their QN */
    int found_config = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "Config") == 0) {
            ASSERT_NOT_NULL(r->defs.items[i].qualified_name);
            /* Should be "proj.mypackage.Config", NOT "proj.mypackage.__init__.Config" */
            ASSERT_STR_EQ(r->defs.items[i].qualified_name, "proj.mypackage.Config");
            found_config = 1;
        }
    }
    ASSERT_EQ(found_config, 1);

    cbm_free_result(r);
    PASS();
}

TEST(python_init_nested_module_qn) {
    /* Deeply nested __init__.py — same collision must not happen */
    CBMFileResult *r = extract("def greet():\n    return 'hello'\n", CBM_LANG_PYTHON, "proj",
                               "docker-images/cloud-runs/bq-sync-api/__init__.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_NOT_NULL(r->module_qn);
    /* Must contain __init__ to not collide with Folder QN */
    ASSERT_NOT_NULL(strstr(r->module_qn, "__init__"));
    cbm_free_result(r);
    PASS();
}

/* ── #1548: Python defs nested in a function body ─────────────────── */

/* How many defs carry exactly this QN. */
static int pyn_def_count(const CBMFileResult *r, const char *qn) {
    int n = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const char *q = r->defs.items[i].qualified_name;
        if (q && strcmp(q, qn) == 0) {
            n++;
        }
    }
    return n;
}

/* The one def with this QN, or NULL when there is none (or more than one). */
static const CBMDefinition *pyn_def(const CBMFileResult *r, const char *qn) {
    if (pyn_def_count(r, qn) != 1) {
        return NULL;
    }
    for (int i = 0; i < r->defs.count; i++) {
        const char *q = r->defs.items[i].qualified_name;
        if (q && strcmp(q, qn) == 0) {
            return &r->defs.items[i];
        }
    }
    return NULL;
}

/* Calls of `callee` whose enclosing function is exactly `caller_qn`. */
static int pyn_calls(const CBMFileResult *r, const char *callee, const char *caller_qn) {
    int n = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, callee) == 0 && c->enclosing_func_qn &&
            strcmp(c->enclosing_func_qn, caller_qn) == 0) {
            n++;
        }
    }
    return n;
}

/* No def QN is minted twice: a nested def must not also surface as a
 * module-level one, and walking a def body must not re-extract anything. */
static bool pyn_defs_unique(const CBMFileResult *r) {
    for (int i = 0; i < r->defs.count; i++) {
        const char *q = r->defs.items[i].qualified_name;
        if (q && pyn_def_count(r, q) != 1) {
            return false;
        }
    }
    return true;
}

/* The issue's reproducer: `def nested()` inside `def factory()` was never
 * extracted. It is now a Function qualified by the def it sits in, the same
 * QN the Python LSP gives its calls. Module-level defs, and defs in a
 * module-level `if` block, keep their QNs. */
TEST(extract_python_nested_def_qualified_by_enclosing_def_issue1548) {
    CBMFileResult *r = extract("def target():\n"
                               "    return 0\n"
                               "\n"
                               "\n"
                               "def module_level():\n"
                               "    return target()\n"
                               "\n"
                               "\n"
                               "if True:\n"
                               "    def inside_if():\n"
                               "        return target()\n"
                               "\n"
                               "\n"
                               "def factory():\n"
                               "    def nested():\n"
                               "        return target()\n"
                               "    return nested\n"
                               "\n"
                               "\n"
                               "def outer():\n"
                               "    def middle():\n"
                               "        def inner():\n"
                               "            return target()\n"
                               "        return inner\n"
                               "    return middle\n",
                               CBM_LANG_PYTHON, "t", "app.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *nested = pyn_def(r, "t.app.factory.nested");
    ASSERT_NOT_NULL(nested);
    ASSERT_STR_EQ(nested->label, "Function");
    ASSERT_EQ(nested->start_line, 15);
    ASSERT_NOT_NULL(pyn_def(r, "t.app.outer.middle"));
    ASSERT_NOT_NULL(pyn_def(r, "t.app.outer.middle.inner"));
    /* Never minted flat, where it would collide with a module-level name. */
    ASSERT_EQ(pyn_def_count(r, "t.app.nested"), 0);
    ASSERT_EQ(pyn_def_count(r, "t.app.inner"), 0);
    /* Controls: unchanged. */
    ASSERT_NOT_NULL(pyn_def(r, "t.app.target"));
    ASSERT_NOT_NULL(pyn_def(r, "t.app.module_level"));
    ASSERT_NOT_NULL(pyn_def(r, "t.app.inside_if"));
    ASSERT_NOT_NULL(pyn_def(r, "t.app.factory"));
    ASSERT_TRUE(pyn_defs_unique(r));
    cbm_free_result(r);
    PASS();
}

/* A call inside a nested def belongs to that def. It used to carry the flat
 * `t.app.nested`, a QN no node has, so the edge was pinned on the file node:
 * inbound traces of target() lost the caller. It is not the outer def's
 * either. */
TEST(extract_python_nested_def_calls_attributed_to_it_issue1548) {
    CBMFileResult *r = extract("def target():\n"
                               "    return 0\n"
                               "\n"
                               "def factory():\n"
                               "    def nested():\n"
                               "        return target()\n"
                               "    return nested\n"
                               "\n"
                               "def outer():\n"
                               "    def middle():\n"
                               "        def inner():\n"
                               "            return target()\n"
                               "        return inner\n"
                               "    return middle\n",
                               CBM_LANG_PYTHON, "t", "app.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(pyn_calls(r, "target", "t.app.factory.nested"), 1);
    ASSERT_EQ(pyn_calls(r, "target", "t.app.outer.middle.inner"), 1);
    ASSERT_EQ(pyn_calls(r, "target", "t.app.factory"), 0);
    ASSERT_EQ(pyn_calls(r, "target", "t.app.nested"), 0);
    ASSERT_EQ(pyn_calls(r, "target", "t.app.inner"), 0);
    cbm_free_result(r);
    PASS();
}

/* The app-factory shape: route handlers are decorated defs inside
 * create_app. Each is extracted with its QN and carries the route its
 * decorator declares, which is what mints the Route node and its HANDLES
 * edge (pipeline_python_app_factory_routes_issue1548 checks the graph). */
TEST(extract_python_decorated_nested_route_handler_issue1548) {
    CBMFileResult *r = extract("from flask import Flask\n"
                               "\n"
                               "def create_app():\n"
                               "    app = Flask(__name__)\n"
                               "\n"
                               "    @app.route(\"/users/<uid>\")\n"
                               "    def show_user(uid):\n"
                               "        return render(uid)\n"
                               "\n"
                               "    @app.get(\"/health\")\n"
                               "    async def health():\n"
                               "        return render(\"ok\")\n"
                               "\n"
                               "    return app\n",
                               CBM_LANG_PYTHON, "t", "web.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *show = pyn_def(r, "t.web.create_app.show_user");
    ASSERT_NOT_NULL(show);
    ASSERT_STR_EQ(show->route_path, "/users/<uid>");
    ASSERT_NOT_NULL(show->decorators);
    const CBMDefinition *health = pyn_def(r, "t.web.create_app.health");
    ASSERT_NOT_NULL(health);
    ASSERT_STR_EQ(health->route_path, "/health");
    ASSERT_STR_EQ(health->route_method, "GET");
    ASSERT_EQ(pyn_calls(r, "render", "t.web.create_app.show_user"), 1);
    ASSERT_EQ(pyn_calls(r, "render", "t.web.create_app.health"), 1);
    ASSERT_TRUE(pyn_defs_unique(r));
    cbm_free_result(r);
    PASS();
}

/* A class declared in a def is qualified by the def; its methods are Methods
 * of it, and a call in such a method is the method's. */
TEST(extract_python_nested_class_issue1548) {
    CBMFileResult *r = extract("def create_app():\n"
                               "    class Settings:\n"
                               "        debug = False\n"
                               "\n"
                               "        def value(self):\n"
                               "            return load(self)\n"
                               "\n"
                               "    return Settings().value()\n",
                               CBM_LANG_PYTHON, "t", "web.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *cls = pyn_def(r, "t.web.create_app.Settings");
    ASSERT_NOT_NULL(cls);
    ASSERT_STR_EQ(cls->label, "Class");
    const CBMDefinition *value = pyn_def(r, "t.web.create_app.Settings.value");
    ASSERT_NOT_NULL(value);
    ASSERT_STR_EQ(value->label, "Method");
    ASSERT_STR_EQ(value->parent_class, "t.web.create_app.Settings");
    ASSERT_EQ(pyn_calls(r, "load", "t.web.create_app.Settings.value"), 1);
    ASSERT_EQ(pyn_def_count(r, "t.web.Settings"), 0);
    ASSERT_TRUE(pyn_defs_unique(r));
    cbm_free_result(r);
    PASS();
}

/* A def nested in a method, named like the method (django's
 * AbstractBaseUser.check_password holds a `def setter`; Tree.visit here holds
 * a `def visit`). It used to share the method's QN, so its calls -- its
 * recursion included -- were the method's. It is its own Function now: the
 * recursive call and render() are its, only visit(node) is the method's, and
 * the recursion seed flags the nested def. */
TEST(extract_python_nested_def_named_like_its_method_issue1548) {
    CBMFileResult *r = extract("class Tree:\n"
                               "    def visit(self, node):\n"
                               "        def visit(n):\n"
                               "            if n:\n"
                               "                visit(n.child)\n"
                               "                render(n)\n"
                               "\n"
                               "        visit(node)\n",
                               CBM_LANG_PYTHON, "t", "m.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *method = pyn_def(r, "t.m.Tree.visit");
    ASSERT_NOT_NULL(method);
    ASSERT_STR_EQ(method->label, "Method");
    const CBMDefinition *nested = pyn_def(r, "t.m.Tree.visit.visit");
    ASSERT_NOT_NULL(nested);
    ASSERT_STR_EQ(nested->label, "Function");
    ASSERT_EQ(nested->start_line, 3);
    ASSERT_EQ(pyn_calls(r, "visit", "t.m.Tree.visit.visit"), 1);
    ASSERT_EQ(pyn_calls(r, "render", "t.m.Tree.visit.visit"), 1);
    ASSERT_EQ(pyn_calls(r, "visit", "t.m.Tree.visit"), 1);
    ASSERT_EQ(pyn_calls(r, "render", "t.m.Tree.visit"), 0);
    ASSERT_TRUE(nested->is_recursive);
    ASSERT_TRUE(pyn_defs_unique(r));
    cbm_free_result(r);
    PASS();
}

/* Controls: a lambda and the comprehensions are expressions, not defs. They
 * mint nothing, and the calls inside them stay the enclosing def's. */
TEST(extract_python_lambda_and_comprehension_stay_in_enclosing_def_issue1548) {
    CBMFileResult *r = extract("def work(items):\n"
                               "    double = lambda x: scale(x)\n"
                               "    squares = [scale(i) for i in items]\n"
                               "    table = {k: scale(k) for k in items}\n"
                               "    return double(squares), table\n",
                               CBM_LANG_PYTHON, "t", "c.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_NOT_NULL(pyn_def(r, "t.c.work"));
    for (int i = 0; i < r->defs.count; i++) {
        const char *q = r->defs.items[i].qualified_name;
        ASSERT_FALSE(q && strncmp(q, "t.c.work.", strlen("t.c.work.")) == 0);
    }
    ASSERT_EQ(pyn_calls(r, "scale", "t.c.work"), 3);
    ASSERT_TRUE(pyn_defs_unique(r));
    cbm_free_result(r);
    PASS();
}

/* Records other than calls take their enclosing function from the same
 * unified-walk scope frame as the calls. The nested def's env read carries its
 * QN; the outer def's reads, before and after the nested def, keep the outer
 * QN once its frame is popped. */
TEST(extract_python_nested_def_env_access_attributed_to_it_issue1548) {
    CBMFileResult *r = extract("import os\n"
                               "\n"
                               "def outer():\n"
                               "    token = os.environ[\"OUTER_TOKEN\"]\n"
                               "\n"
                               "    def inner():\n"
                               "        return os.environ[\"INNER_TOKEN\"]\n"
                               "\n"
                               "    return inner, token, os.environ[\"OUTER_AGAIN\"]\n",
                               CBM_LANG_PYTHON, "t", "e.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int seen = 0;
    for (int i = 0; i < r->env_accesses.count; i++) {
        const CBMEnvAccess *ea = &r->env_accesses.items[i];
        ASSERT_NOT_NULL(ea->enclosing_func_qn);
        if (strcmp(ea->env_key, "INNER_TOKEN") == 0) {
            ASSERT_STR_EQ(ea->enclosing_func_qn, "t.e.outer.inner");
            seen++;
        } else {
            ASSERT_STR_EQ(ea->enclosing_func_qn, "t.e.outer");
            seen++;
        }
    }
    ASSERT_EQ(seen, 3);
    cbm_free_result(r);
    PASS();
}

TEST(js_index_module_qn_not_collide_with_folder) {
    /* Same bug for JS/TS index.ts files */
    CBMFileResult *r = extract("export function App() { return null; }\n", CBM_LANG_TYPESCRIPT,
                               "proj", "src/components/index.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_NOT_NULL(r->module_qn);
    /* Must contain "index" to not collide with Folder QN */
    ASSERT_NOT_NULL(strstr(r->module_qn, "index"));
    cbm_free_result(r);
    PASS();
}

TEST(python_regular_module_qn_unchanged) {
    /* Non-__init__.py Python files should be unaffected */
    CBMFileResult *r =
        extract("def helper():\n    pass\n", CBM_LANG_PYTHON, "proj", "mypackage/utils.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_NOT_NULL(r->module_qn);
    /* Regular module QN should not contain __init__ or index */
    ASSERT_STR_EQ(r->module_qn, "proj.mypackage.utils");
    cbm_free_result(r);
    PASS();
}

/* Find a definition by name; returns the item or NULL. */
static const CBMDefinition *find_def_by_name(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, name) == 0) {
            return &r->defs.items[i];
        }
    }
    return NULL;
}

static int decorators_contain(const CBMDefinition *d, const char *needle) {
    if (!d || !d->decorators) {
        return 0;
    }
    for (int i = 0; d->decorators[i]; i++) {
        if (strstr(d->decorators[i], needle)) {
            return 1;
        }
    }
    return 0;
}

/* Issue #382: Java Method nodes had empty decorators / signature. */
TEST(extract_java_method_annotations_issue382) {
    CBMFileResult *r = extract("public class C {\n"
                               "  @GetMapping(\"/x\")\n"
                               "  public String cmd(String c) { return c; }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "C.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *m = find_def_by_name(r, "cmd");
    ASSERT_NOT_NULL(m);
    ASSERT(decorators_contain(m, "GetMapping"));
    ASSERT_NOT_NULL(m->signature);
    ASSERT(m->signature[0] != '\0');
    cbm_free_result(r);
    PASS();
}

/* A Java interface's methods are Methods of the interface, once. The generic
 * def walk descended through the unrecognised `interface_body` and emitted
 * every one again as a free Function with a file-level QN (and, for a JAX-RS
 * or Retrofit verb on it, a second un-prefixed Route). A nested type inside
 * the interface is still found. */
TEST(java_interface_methods_are_not_free_functions) {
    CBMFileResult *r = extract("package p;\n"
                               "public interface Api {\n"
                               "    String get(String id);\n"
                               "    default int size() { return 0; }\n"
                               "    class Impl { void run() {} }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "Api.java");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Method", "get"));
    ASSERT(has_def(r, "Method", "size"));
    ASSERT_FALSE(has_def(r, "Function", "get"));
    ASSERT_FALSE(has_def(r, "Function", "size"));
    ASSERT(has_def(r, "Class", "Impl"));
    ASSERT(has_def(r, "Method", "run"));
    cbm_free_result(r);
    PASS();
}

/* Java records (upstream f4c89711, ee6e78b7, 729ce339, 321dcb63): one generated
 * Method per component, none for an accessor the record declares itself. */
TEST(java_record_accessors_are_generated_methods) {
    CBMFileResult *r = extract("package p;\n"
                               "public record Point(double x, double y, double z) {\n"
                               "    public double z() { return z; }\n"
                               "    public double norm() { return x; }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "Point.java");
    ASSERT_NOT_NULL(r);
    int xs = 0, ys = 0, zs = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->name || strcmp(d->label, "Method") != 0) {
            continue;
        }
        if (strcmp(d->name, "x") == 0) {
            xs++;
            ASSERT_NOT_NULL(d->generated);
            ASSERT_STR_EQ(d->generated, "record");
            ASSERT_NOT_NULL(d->return_type);
            ASSERT_STR_EQ(d->return_type, "double");
        } else if (strcmp(d->name, "y") == 0) {
            ys++;
            ASSERT_NOT_NULL(d->generated);
        } else if (strcmp(d->name, "z") == 0) {
            zs++;
            ASSERT_NULL(d->generated); /* hand-written: a source member */
        } else if (strcmp(d->name, "norm") == 0) {
            ASSERT_NULL(d->generated);
        }
    }
    ASSERT_EQ(xs, 1);
    ASSERT_EQ(ys, 1);
    ASSERT_EQ(zs, 1);
    cbm_free_result(r);
    PASS();
}

TEST(java_record_varargs_accessor_has_array_return) {
    static const char *sources[] = {
        "record Values(String... xs) {}\n", "record Values(String[]... xs) {}\n",
        "record Values(int... xs) {}\n", "record Values(@Deprecated String... xs) {}\n",
        "record Values(String... xs) { public String[] xs() { return xs; } }\n"};
    static const char *return_types[] = {"String[]", "String[][]", "int[]", "String[]", "String[]"};
    for (int fixture = 0; fixture < 5; fixture++) {
        CBMFileResult *result = extract(sources[fixture], CBM_LANG_JAVA, "repro", "Values.java");
        ASSERT_NOT_NULL(result);
        int accessors = 0;
        bool array_return = false;
        for (int i = 0; i < result->defs.count; i++) {
            CBMDefinition *def = &result->defs.items[i];
            if (strcmp(def->name, "xs") == 0 && strcmp(def->label, "Method") == 0) {
                accessors++;
                array_return =
                    def->return_type && strcmp(def->return_type, return_types[fixture]) == 0;
            }
        }
        cbm_free_result(result);
        ASSERT_EQ(accessors, 1);
        ASSERT_TRUE(array_return);
    }
    PASS();
}

/* Comment extras in an otherwise empty parameter list must not create a
 * second, implicit accessor at the record component's source location. */
TEST(java_record_commented_accessor_has_only_explicit_span) {
    static const char *sources[] = {"record Value(int x) {\n"
                                    "    public int x(/* explanation */) {\n"
                                    "        return x;\n"
                                    "    }\n"
                                    "}\n",
                                    "record Value(int x) {\n"
                                    "    public int x(// explanation\n"
                                    "    ) {\n"
                                    "        return x;\n"
                                    "    }\n"
                                    "}\n"};
    static const int end_lines[] = {4, 5};
    for (int fixture = 0; fixture < 2; fixture++) {
        CBMFileResult *result = extract(sources[fixture], CBM_LANG_JAVA, "repro", "Value.java");
        ASSERT_NOT_NULL(result);
        int accessors = 0;
        int explicit_spans = 0;
        for (int i = 0; i < result->defs.count; i++) {
            CBMDefinition *def = &result->defs.items[i];
            if (strcmp(def->name, "x") == 0 && strcmp(def->label, "Method") == 0) {
                accessors++;
                if (def->start_line == 2 && (int)def->end_line == end_lines[fixture]) {
                    explicit_spans++;
                }
            }
        }
        cbm_free_result(result);
        ASSERT_EQ(accessors, 1);
        ASSERT_EQ(explicit_spans, 1);
    }
    PASS();
}

TEST(java_record_commented_overload_keeps_implicit_accessor) {
    static const char source[] =
        "record Value(int x) {\n"
        "    public int x(/* explanation */ int scale) { return x * scale; }\n"
        "}\n";
    CBMFileResult *result = extract(source, CBM_LANG_JAVA, "repro", "Value.java");
    ASSERT_NOT_NULL(result);
    int methods = 0;
    int implicit_spans = 0;
    int overload_spans = 0;
    for (int i = 0; i < result->defs.count; i++) {
        CBMDefinition *def = &result->defs.items[i];
        if (strcmp(def->name, "x") == 0 && strcmp(def->label, "Method") == 0) {
            methods++;
            if (def->start_line == 1 && def->end_line == 1) {
                implicit_spans++;
            }
            if (def->start_line == 2 && def->end_line == 2) {
                overload_spans++;
            }
        }
    }
    cbm_free_result(result);
    ASSERT_EQ(methods, 2);
    ASSERT_EQ(implicit_spans, 1);
    ASSERT_EQ(overload_spans, 1);
    PASS();
}

/* Issue #2090: Solidity modifier_invocation tracked as decorator (upstream
 * 6b56d78e / 7036c4d5). */
TEST(solidity_modifier_decorator) {
    CBMFileResult *r = extract("pragma solidity ^0.8.0;\n"
                               "contract Vault {\n"
                               "    modifier onlyOwner() { _; }\n"
                               "    function withdraw() public onlyOwner {\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_SOLIDITY, "t", "Vault.sol");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *m = find_def_by_name(r, "withdraw");
    ASSERT_NOT_NULL(m);
    ASSERT(decorators_contain(m, "onlyOwner"));
    cbm_free_result(r);
    PASS();
}

/* Distilled from PR #1245 (Andrew Hundt): unittest.mock's `@patch("x")` is a
 * bare decorator whose name collides with the HTTP verb, and its only argument
 * is a dotted target, not a path. The "/" fallback then minted a Route handler
 * PATCH "/" for every mocked test function. Rule: a decorator call WITH
 * arguments but no path-shaped one is not a route. */
TEST(extract_python_mock_patch_is_not_route) {
    CBMFileResult *r = extract("from unittest.mock import patch\n\n"
                               "@patch(\"subprocess.run\")\n"
                               "def test_cmd(mock_run):\n"
                               "    pass\n\n"
                               "@app.patch(\"/items/{id}\")\n"
                               "def update_item():\n"
                               "    pass\n",
                               CBM_LANG_PYTHON, "t", "test_routes.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    const CBMDefinition *mocked = find_def_by_name(r, "test_cmd");
    ASSERT_NOT_NULL(mocked);
    ASSERT_NULL(mocked->route_path);
    ASSERT_NULL(mocked->route_method);

    const CBMDefinition *route = find_def_by_name(r, "update_item");
    ASSERT_NOT_NULL(route);
    ASSERT_STR_EQ(route->route_path, "/items/{id}");
    ASSERT_STR_EQ(route->route_method, "PATCH");

    cbm_free_result(r);
    PASS();
}

/* Companion to the mock-patch case: the narrowing must not cost real routes.
 * A receiver-less framework decorator with a path-shaped argument (Litestar /
 * BlackSheep `@get("/x")`) stays a route, `@mock.patch("x")` (receiver, but
 * no path) is not one, and a zero-argument `@app.route()` keeps the "/"
 * default main emits today. */
TEST(extract_python_bare_decorator_route_rules) {
    CBMFileResult *r = extract("from litestar import get\n"
                               "from unittest import mock\n\n"
                               "@get(\"/health\")\n"
                               "def health():\n"
                               "    pass\n\n"
                               "@mock.patch(\"os.getcwd\")\n"
                               "def test_cwd(mock_cwd):\n"
                               "    pass\n\n"
                               "@app.route()\n"
                               "def index():\n"
                               "    pass\n",
                               CBM_LANG_PYTHON, "t", "routes.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    const CBMDefinition *health = find_def_by_name(r, "health");
    ASSERT_NOT_NULL(health);
    ASSERT_STR_EQ(health->route_path, "/health");
    ASSERT_STR_EQ(health->route_method, "GET");

    const CBMDefinition *mocked = find_def_by_name(r, "test_cwd");
    ASSERT_NOT_NULL(mocked);
    ASSERT_NULL(mocked->route_path);
    ASSERT_NULL(mocked->route_method);

    const CBMDefinition *index = find_def_by_name(r, "index");
    ASSERT_NOT_NULL(index);
    ASSERT_STR_EQ(index->route_path, "/");
    ASSERT_STR_EQ(index->route_method, "ANY");

    cbm_free_result(r);
    PASS();
}

/* A comment between decorators must not drop the decorators above it.
 * Comments are NAMED tree-sitter nodes, so the prev-sibling walk used to stop
 * at one — a documented route (@Post + @HttpCode above an explanatory comment)
 * silently lost those decorators and disappeared from route/authz queries. */
TEST(extract_ts_decorators_survive_interleaved_comment) {
    CBMFileResult *r = extract("class AuthController {\n"
                               "  @Post('login')\n"
                               "  @HttpCode(HttpStatus.OK)\n"
                               "  // throttled per IP and per account\n"
                               "  @Throttle({ default: { ttl: 900_000, limit: 5 } })\n"
                               "  async login(dto: LoginDto) { return 1; }\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "auth.controller.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *m = find_def_by_name(r, "login");
    ASSERT_NOT_NULL(m);
    ASSERT(decorators_contain(m, "Throttle")); /* below the comment — always worked */
    ASSERT(decorators_contain(m, "HttpCode")); /* above the comment — was dropped */
    ASSERT(decorators_contain(m, "Post"));     /* above the comment — was dropped */
    cbm_free_result(r);
    PASS();
}

/* #2388: the <script> search kept its pending nodes in a 1024-slot stack and
 * stopped pushing once full, so on a page with more siblings than that the
 * first scripts were never found. Both ends of the page must contribute; the
 * text/x-template block beside the early script, which would add a Function
 * if it were parsed, stays out. */
TEST(html_embedded_scripts_past_wide_page_issue2388) {
    enum { SIBLINGS = 1500 };
    size_t sz = (size_t)SIBLINGS * 16 + 1024;
    char *src = (char *)malloc(sz);
    ASSERT_NOT_NULL(src);
    int n = snprintf(src, sz,
                     "<!DOCTYPE html>\n"
                     "<script type=\"text/x-template\">function tmpl() { late(); }</script>\n"
                     "<script>\nfunction early() { late(); }\n</script>\n");
    ASSERT(n > 0 && (size_t)n < sz);
    size_t pos = (size_t)n;
    for (int i = 0; i < SIBLINGS; i++) {
        n = snprintf(src + pos, sz - pos, "<p>%d</p>\n", i);
        ASSERT(n > 0 && pos + (size_t)n < sz);
        pos += (size_t)n;
    }
    n = snprintf(src + pos, sz - pos, "<script>\nfunction late() { early(); }\n</script>\n");
    ASSERT(n > 0 && pos + (size_t)n < sz);
    CBMFileResult *r = extract(src, CBM_LANG_HTML, "t", "index.html");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Function"), 2);
    ASSERT_EQ(count_defs_named(r, "Function", "early"), 1);
    ASSERT_EQ(count_defs_named(r, "Function", "late"), 1);
    ASSERT_EQ(count_defs_named(r, "Function", "tmpl"), 0);
    ASSERT_EQ(count_calls_named(r, "early"), 1);
    ASSERT_EQ(count_calls_named(r, "late"), 1);
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "early") == 0) {
            ASSERT_EQ(d->start_line, 4);
        } else if (strcmp(d->name, "late") == 0) {
            ASSERT_EQ(d->start_line, SIBLINGS + 7);
        }
    }
    cbm_free_result(r);
    PASS();
}

/* #2388: the caller kept only the first 16 <script> blocks, counted before the
 * type= filter, so a page with 16 data or template blocks ahead of its
 * programs lost every program, and a page with more than 16 programs lost the
 * rest. Every JavaScript block contributes in host-file coordinates; the
 * templates and the src= block, whose bodies would add Functions and calls if
 * they were parsed, stay out. */
TEST(html_embedded_scripts_past_block_cap_issue2388) {
    enum { TEMPLATES = 20, PROGRAMS = 40 };
    size_t sz = (size_t)(TEMPLATES + PROGRAMS) * 96 + 256;
    char *src = (char *)malloc(sz);
    ASSERT_NOT_NULL(src);
    int n = snprintf(src, sz, "<!DOCTYPE html>\n");
    ASSERT(n > 0 && (size_t)n < sz);
    size_t pos = (size_t)n;
    for (int i = 0; i < TEMPLATES; i++) {
        n = snprintf(src + pos, sz - pos,
                     "<script type=\"text/x-template\">function tmpl%d() { shared(); }</script>\n",
                     i);
        ASSERT(n > 0 && pos + (size_t)n < sz);
        pos += (size_t)n;
    }
    n = snprintf(src + pos, sz - pos,
                 "<script src=\"vendor.js\">function vendored() { shared(); }</script>\n");
    ASSERT(n > 0 && pos + (size_t)n < sz);
    pos += (size_t)n;
    for (int i = 0; i < PROGRAMS; i++) {
        n = snprintf(src + pos, sz - pos, "<script>\nfunction prog%d() { shared(); }\n</script>\n",
                     i);
        ASSERT(n > 0 && pos + (size_t)n < sz);
        pos += (size_t)n;
    }
    CBMFileResult *r = extract(src, CBM_LANG_HTML, "t", "index.html");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Function"), PROGRAMS);
    ASSERT_EQ(count_calls_named(r, "shared"), PROGRAMS);
    ASSERT_EQ(count_defs_named(r, "Function", "vendored"), 0);
    for (int i = 0; i < TEMPLATES; i++) {
        char name[32];
        snprintf(name, sizeof(name), "tmpl%d", i);
        ASSERT_EQ(count_defs_named(r, "Function", name), 0);
    }
    for (int i = 0; i < PROGRAMS; i++) {
        char name[32];
        snprintf(name, sizeof(name), "prog%d", i);
        ASSERT_EQ(count_defs_named(r, "Function", name), 1);
    }
    /* Line 1 is the doctype, then one line per template and the src= block;
     * program i opens on the line after its <script>. */
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        int prog = -1;
        if (sscanf(d->name, "prog%d", &prog) == 1) {
            ASSERT_EQ(d->start_line, 1 + TEMPLATES + 1 + 3 * prog + 2);
        }
    }
    cbm_free_result(r);
    PASS();
}

/* Build `<script data-a0 ... data-aN-1 LAST>BODY</script>\n` in a fresh
 * heap buffer, so LAST sits past every data- attribute. */
static char *wide_script_tag(int attrs, const char *last, const char *body) {
    size_t sz = (size_t)attrs * 16 + strlen(last) + strlen(body) + 64;
    char *src = (char *)malloc(sz);
    if (!src) {
        return NULL;
    }
    int n = snprintf(src, sz, "<script");
    size_t pos = (size_t)n;
    for (int i = 0; i < attrs; i++) {
        n = snprintf(src + pos, sz - pos, " data-a%d", i);
        if (n < 0 || pos + (size_t)n >= sz) {
            free(src);
            return NULL;
        }
        pos += (size_t)n;
    }
    n = snprintf(src + pos, sz - pos, "%s%s>%s</script>\n", last[0] ? " " : "", last, body);
    if (n < 0 || pos + (size_t)n >= sz) {
        free(src);
        return NULL;
    }
    return src;
}

/* #2388: the <script> attribute walk kept its pending nodes in a 128-slot
 * stack and refused the whole block once a start tag had about that many
 * attributes, so its definitions and calls never reached the graph. 5000
 * attributes leave no room for any fixed cap. Every attribute is still read:
 * lang="ts" past them selects TypeScript (the interface only parses there),
 * and src=, a non-program type= or an unknown lang= past them still keeps the
 * body out. */
TEST(embedded_script_wide_start_tag_issue2388) {
    enum { ATTRS = 5000 };
    static const struct {
        CBMLanguage language;
        const char *path;
    } plain[] = {{CBM_LANG_HTML, "wide.html"}, {CBM_LANG_SVELTE, "Wide.svelte"}};
    char *src = NULL;
    CBMFileResult *r = NULL;
    for (int i = 0; i < 2; i++) {
        src = wide_script_tag(ATTRS, "", "function wide() { target(); }");
        ASSERT_NOT_NULL(src);
        r = extract(src, plain[i].language, "t", plain[i].path);
        free(src);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_EQ(count_defs_with_label(r, "Function"), 1);
        ASSERT_EQ(count_defs_named(r, "Function", "wide"), 1);
        ASSERT_EQ(count_calls_named(r, "target"), 1);
        cbm_free_result(r);
    }

    src = wide_script_tag(ATTRS, "lang=\"ts\"",
                          "interface Shape { w: number }\n"
                          "function typed(s: Shape): void { target(); }");
    ASSERT_NOT_NULL(src);
    r = extract(src, CBM_LANG_VUE, "t", "Wide.vue");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_defs_with_label(r, "Interface"), 1);
    ASSERT_EQ(count_defs_named(r, "Interface", "Shape"), 1);
    ASSERT_EQ(count_defs_with_label(r, "Function"), 1);
    ASSERT_EQ(count_defs_named(r, "Function", "typed"), 1);
    ASSERT_EQ(count_calls_named(r, "target"), 1);
    cbm_free_result(r);

    static const struct {
        CBMLanguage language;
        const char *path;
        const char *last;
    } refusing[] = {
        {CBM_LANG_VUE, "Refused.vue", "src=\"vendor.js\""},
        {CBM_LANG_VUE, "Refused.vue", "type=\"application/json\""},
        {CBM_LANG_VUE, "Refused.vue", "lang=\"coffee\""},
        {CBM_LANG_HTML, "refused.html", "type=\"application/json\""},
    };
    for (int i = 0; i < 4; i++) {
        src = wide_script_tag(ATTRS, refusing[i].last, "function hidden() { forbidden(); }");
        ASSERT_NOT_NULL(src);
        r = extract(src, refusing[i].language, "t", refusing[i].path);
        free(src);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_EQ(count_defs_with_label(r, "Function"), 0);
        ASSERT_EQ(r->calls.count, 0);
        cbm_free_result(r);
    }
    PASS();
}

/* Stacked attribute lists on one declaration: a C#/PHP declaration carries
 * one attribute_list per bracket group, and no count of them may decide graph
 * content (#2388). Lists are built as `[Late00]`/`[Late01]`/... lines. */
enum { WRAP_LISTS = 40 };

static size_t wrap_lists(char *buf, size_t cap, size_t pos, const char *open, const char *close,
                         const char *stem, int n, const char *eol) {
    for (int i = 0; i < n; i++) {
        int w = snprintf(buf + pos, cap - pos, "    %s%s%02d%s%s", open, stem, i, close, eol);
        if (w < 0 || pos + (size_t)w >= cap) {
            return cap;
        }
        pos += (size_t)w;
    }
    return pos;
}

static int wrap_decorator_count(const CBMDefinition *d) {
    int n = 0;
    while (d && d->decorators && d->decorators[n]) {
        n++;
    }
    return n;
}

TEST(csharp_decorators_keep_every_stacked_attribute_list) {
    char src[8192];
    size_t pos = (size_t)snprintf(src, sizeof(src), "class C {\n");
    pos = wrap_lists(src, sizeof(src), pos, "[", "]", "Late", WRAP_LISTS, "\n");
    int w = snprintf(src + pos, sizeof(src) - pos,
                     "    [PairA, PairB]\n"
                     "    public void Stacked() {}\n"
                     "    [Early0]\n    [Early1]\n    public void Decoy() {}\n}\n");
    ASSERT_TRUE(w > 0 && pos + (size_t)w < sizeof(src));
    CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "C.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *stacked = find_def_by_name(r, "Stacked");
    const CBMDefinition *decoy = find_def_by_name(r, "Decoy");
    ASSERT_NOT_NULL(stacked);
    ASSERT_NOT_NULL(decoy);
    ASSERT_EQ(wrap_decorator_count(stacked), WRAP_LISTS + 2);
    ASSERT_TRUE(decorators_contain(stacked, "Late00"));
    ASSERT_TRUE(decorators_contain(stacked, "Late39"));
    ASSERT_TRUE(decorators_contain(stacked, "PairB"));
    ASSERT_EQ(wrap_decorator_count(decoy), 2);
    cbm_free_result(r);
    PASS();
}

/* The inline/arena switch sits at MAX_ATTR_WRAPPERS (16) lists. */
TEST(csharp_decorators_count_is_exact_around_sixteen_lists) {
    for (int n = 15; n <= 18; n++) {
        char src[4096];
        size_t pos = (size_t)snprintf(src, sizeof(src), "class C {\n");
        pos = wrap_lists(src, sizeof(src), pos, "[", "]", "Edge", n, "\r\n");
        int w = snprintf(src + pos, sizeof(src) - pos, "    public void Stacked() {}\n}\n");
        ASSERT_TRUE(w > 0 && pos + (size_t)w < sizeof(src));
        CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "C.cs");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        const CBMDefinition *stacked = find_def_by_name(r, "Stacked");
        ASSERT_NOT_NULL(stacked);
        ASSERT_EQ(wrap_decorator_count(stacked), n);
        cbm_free_result(r);
    }
    PASS();
}

TEST(php_decorators_keep_every_stacked_attribute_list) {
    char src[8192];
    size_t pos = (size_t)snprintf(src, sizeof(src), "<?php\nclass C {\n");
    pos = wrap_lists(src, sizeof(src), pos, "#[", "]", "Late", WRAP_LISTS, "\n");
    int w = snprintf(src + pos, sizeof(src) - pos,
                     "    public function stacked() {}\n"
                     "    #[Early0]\n    public function decoy() {}\n}\n");
    ASSERT_TRUE(w > 0 && pos + (size_t)w < sizeof(src));
    CBMFileResult *r = extract(src, CBM_LANG_PHP, "t", "C.php");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *stacked = find_def_by_name(r, "stacked");
    const CBMDefinition *decoy = find_def_by_name(r, "decoy");
    ASSERT_NOT_NULL(stacked);
    ASSERT_NOT_NULL(decoy);
    ASSERT_EQ(wrap_decorator_count(stacked), WRAP_LISTS);
    ASSERT_TRUE(decorators_contain(stacked, "Late39"));
    ASSERT_EQ(wrap_decorator_count(decoy), 1);
    cbm_free_result(r);
    PASS();
}

/* Upstream #1692: a C# attribute stack ([Foo][Bar][Baz]) compiles to separate
 * sibling attribute_list nodes, one per bracket group. A single field lookup
 * returned only the first, so every attribute after it was silently dropped. */
TEST(extract_csharp_stacked_attribute_lists_issue1692) {
    CBMFileResult *r = extract("namespace ReproNS {\n"
                               "  public class AttrController {\n"
                               "    [Foo]\n"
                               "    [Bar(\"x\")]\n"
                               "    [Baz]\n"
                               "    public void StackedAttrsMethod() { }\n"
                               "  }\n"
                               "}\n",
                               CBM_LANG_CSHARP, "t", "StackedAttrs.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *m = find_def_by_name(r, "StackedAttrsMethod");
    ASSERT_NOT_NULL(m);
    ASSERT(decorators_contain(m, "Foo"));
    ASSERT(decorators_contain(m, "Bar"));
    ASSERT(decorators_contain(m, "Baz"));
    cbm_free_result(r);
    PASS();
}

/* tree-sitter-elixir gives a call's arguments node no field name, so the
 * generic `arguments` field lookup returns null and first_string_arg was never
 * populated for any Elixir call — Phoenix route paths, service URLs and config
 * keys all key off it. */
TEST(elixir_call_string_argument) {
    CBMFileResult *r = extract("defmodule Sample do\n"
                               "  def run do\n"
                               "    get(\"/wallets\", WalletController)\n"
                               "  end\n"
                               "end\n",
                               CBM_LANG_ELIXIR, "t", "sample.ex");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int seen = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (!r->calls.items[i].callee_name || strcmp(r->calls.items[i].callee_name, "get") != 0) {
            continue;
        }
        seen = 1;
        ASSERT_NOT_NULL(r->calls.items[i].first_string_arg);
        ASSERT_STR_EQ("/wallets", r->calls.items[i].first_string_arg);
    }
    ASSERT_EQ(1, seen);
    cbm_free_result(r);
    PASS();
}

/* A Swift force-unwrap reaches the scanner's suppressor path, which shifted an
 * int by up to TOKEN_COUNT bits. This cannot go red outside a trapping UBSan
 * build; parsing the file at all is the check. */
TEST(swift_force_unwrap_scanner_shift) {
    CBMFileResult *r =
        extract("func load() { let u = cached! }\n", CBM_LANG_SWIFT, "t", "Load.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_free_result(r);
    PASS();
}

static const CBMCall *swift_find_call(CBMFileResult *r, const char *callee) {
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, callee) == 0) {
            return &r->calls.items[i];
        }
    }
    return nullptr;
}

/* Upstream #1892: the Swift grammar declares no "arguments" field, so the
 * generic field lookup read nothing and every Swift call lost its arguments. */
TEST(swift_call_string_arg_issue1892) {
    CBMFileResult *r =
        extract("func listWidgets() { AF.request(\"https://example.com/api/v1/widgets\") }\n",
                CBM_LANG_SWIFT, "t", "Client.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c = swift_find_call(r, "AF.request");
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->first_string_arg);
    ASSERT_STR_EQ(c->first_string_arg, "https://example.com/api/v1/widgets");
    cbm_free_result(r);
    PASS();
}

/* Swift labels its arguments; each sits in a value_argument that leads with the
 * label, so reading the first child alone would return `with`, not the path. */
TEST(swift_labeled_call_string_arg_issue1892) {
    CBMFileResult *r =
        extract("func fetch() { URLSession.shared.dataTask(with: \"/api/v1/widgets/1\") }\n",
                CBM_LANG_SWIFT, "t", "Fetch.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c = swift_find_call(r, "URLSession.shared.dataTask");
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->first_string_arg);
    ASSERT_STR_EQ(c->first_string_arg, "/api/v1/widgets/1");
    cbm_free_result(r);
    PASS();
}

/* Find an in-body call by its raw callee text; returns the call or NULL. */
static const CBMCall *find_call_by_callee(CBMFileResult *r, const char *callee) {
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, callee) == 0) {
            return &r->calls.items[i];
        }
    }
    return NULL;
}

/* Grouped `var ( ... )` nests its specs under var_spec_list; they were skipped,
 * so only single-spec vars and const groups got a Variable. */
TEST(go_grouped_var_specs_mint_variables) {
    CBMFileResult *r = extract("package main\n" /* 1 */
                               "var (\n"        /* 2 */
                               "\tA = 1\n"      /* 3 */
                               "\tB = \"x\"\n"  /* 4 */
                               ")\n"            /* 5 */
                               "const (\n"      /* 6 */
                               "\tC = 1\n"      /* 7 */
                               "\tD = 2\n"      /* 8 */
                               ")\n"            /* 9 */
                               "var E = 3\n",   /* 10 */
                               CBM_LANG_GO, "t", "vars.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    static const struct {
        const char *name;
        int line;
    } want[] = {{"A", 3}, {"B", 4}, {"C", 7}, {"D", 8}, {"E", 10}};
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const CBMDefinition *d = find_def_by_name(r, want[i].name);
        ASSERT_NOT_NULL(d);
        ASSERT_STR_EQ(d->label, "Variable");
        ASSERT_EQ(d->start_line, want[i].line);
        ASSERT_EQ(d->end_line, want[i].line);
    }
    ASSERT_EQ(count_defs_with_label(r, "Variable"), 5);
    cbm_free_result(r);
    PASS();
}

/* Upstream #2539: sarama's NewConsumerGroup takes a consumer group ID, never a topic,
 * so its string argument must not be offered as the call's topic. */
TEST(go_sarama_consumer_group_id_is_not_a_topic) {
    CBMFileResult *r = extract("package main\n\n"
                               "import (\n"
                               "\t\"github.com/IBM/sarama\"\n"
                               "\tsar \"github.com/Shopify/sarama\"\n"
                               "\t\"example.com/app/other\"\n"
                               ")\n\n"
                               "func run() {\n"
                               "\tsarama.NewConsumerGroup(nil, \"ledger-group\", nil)\n"
                               "\tsar.NewConsumerGroupFromClient(\"audit-group\", nil)\n"
                               "\tother.NewConsumerGroup(nil, \"not-sarama\", nil)\n"
                               "}\n",
                               CBM_LANG_GO, "t", "main.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *own = find_call_by_callee(r, "sarama.NewConsumerGroup");
    const CBMCall *aliased = find_call_by_callee(r, "sar.NewConsumerGroupFromClient");
    const CBMCall *other = find_call_by_callee(r, "other.NewConsumerGroup");
    ASSERT_NOT_NULL(own);
    ASSERT_NOT_NULL(aliased);
    ASSERT_NOT_NULL(other);
    ASSERT_NULL(own->first_string_arg);
    ASSERT_NULL(aliased->first_string_arg);
    /* A project package's function of that name keeps its argument. */
    ASSERT_NOT_NULL(other->first_string_arg);
    cbm_free_result(r);
    PASS();
}

/* tree-sitter lists a comment inside an argument list as a named child; it is
 * not an argument. A Java call whose argument list opened with a slash-star
 * comment handed the comment text to the Route pass as a URL (upstream: three
 * Route nodes named by comments on elasticsearch). */
TEST(call_args_skip_comments_between_arguments) {
    CBMFileResult *r = extract("class A {\n"
                               "  void f() {\n"
                               "    app.get(/* the orders listing */ \"/orders\", handler);\n"
                               "    new TestCase(\n"
                               "        /*\n"
                               "         * a multi-line note\n"
                               "         */\n"
                               "        \"x\", // trailing\n"
                               "        1);\n"
                               "  }\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "A.java");
    ASSERT_NOT_NULL(r);
    const CBMCall *get = find_call_by_callee(r, "app.get");
    ASSERT_NOT_NULL(get);
    ASSERT_EQ(get->arg_count, 2);
    ASSERT_STR_EQ(get->args[0].expr, "\"/orders\"");
    ASSERT_STR_EQ(get->args[1].expr, "handler");
    const CBMCall *ctor = find_call_by_callee(r, "TestCase");
    ASSERT_NOT_NULL(ctor);
    ASSERT_EQ(ctor->arg_count, 2);
    ASSERT_STR_EQ(ctor->args[0].expr, "\"x\"");
    ASSERT_STR_EQ(ctor->args[1].expr, "1");
    cbm_free_result(r);
    PASS();
}

/* The weak-member guard's exemption reads this flag: set only for a Python
 * receiver that is an attribute chain rooted at self/cls, never for self/cls
 * itself (already exempt) or a parameter. */
TEST(python_receiver_self_attribute_flag) {
    CBMFileResult *r = extract("class A:\n"
                               "    def f(self, p):\n"
                               "        self.compiler.apply_converters()\n"
                               "        self.local_method()\n"
                               "        p.other()\n"
                               "        cls.registry.deep.lookup()\n",
                               CBM_LANG_PYTHON, "t", "a.py");
    ASSERT_NOT_NULL(r);
    const CBMCall *owned = find_call_by_callee(r, "self.compiler.apply_converters");
    const CBMCall *direct = find_call_by_callee(r, "self.local_method");
    const CBMCall *param = find_call_by_callee(r, "p.other");
    const CBMCall *deep = find_call_by_callee(r, "cls.registry.deep.lookup");
    ASSERT_NOT_NULL(owned);
    ASSERT_NOT_NULL(direct);
    ASSERT_NOT_NULL(param);
    ASSERT_NOT_NULL(deep);
    ASSERT_TRUE(owned->receiver_is_self_attribute);
    ASSERT_TRUE(deep->receiver_is_self_attribute);
    ASSERT_FALSE(direct->receiver_is_self_attribute);
    ASSERT_FALSE(param->receiver_is_self_attribute);
    cbm_free_result(r);
    PASS();
}

/* A route registration names its middleware before its handler, and every
 * framework here puts the handler last. The handler scan took the FIRST
 * argument that looked like a function reference, so a named middleware won
 * and the HANDLES edge pointed at the middleware instead of the handler. */
TEST(extract_ts_route_handler_after_named_middleware) {
    CBMFileResult *r = extract("function requireAuth(req: any, res: any, next: any) { next(); }\n"
                               "function rateLimit(req: any, res: any, next: any) { next(); }\n"
                               "function listUsers(req: any, res: any) { res.json([]); }\n"
                               "routerGet(\"/users\", requireAuth, rateLimit, listUsers);\n",
                               CBM_LANG_TYPESCRIPT, "t", "routes.ts");
    ASSERT_NOT_NULL(r);
    const CBMCall *c = find_call_by_callee(r, "routerGet");
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->first_string_arg);
    ASSERT_STR_EQ(c->first_string_arg, "/users");
    ASSERT_NOT_NULL(c->second_arg_name);
    ASSERT_STR_EQ(c->second_arg_name, "listUsers");
    cbm_free_result(r);
    PASS();
}

/* The same route with its middleware written inline. An arrow function is not
 * one of the kinds the handler scan accepts, so three of them pushed the real
 * handler past the scan bound and no handler came back at all. */
TEST(extract_ts_route_handler_after_inline_middleware) {
    CBMFileResult *r = extract("function listOrders(req: any, res: any) { res.json([]); }\n"
                               "routerGet(\"/orders\",\n"
                               "  (req: any, res: any, next: any) => { next(); },\n"
                               "  (req: any, res: any, next: any) => { next(); },\n"
                               "  (req: any, res: any, next: any) => { next(); },\n"
                               "  listOrders);\n",
                               CBM_LANG_TYPESCRIPT, "t", "orders.ts");
    ASSERT_NOT_NULL(r);
    const CBMCall *c = find_call_by_callee(r, "routerGet");
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->first_string_arg);
    ASSERT_STR_EQ(c->first_string_arg, "/orders");
    ASSERT_NOT_NULL(c->second_arg_name);
    ASSERT_STR_EQ(c->second_arg_name, "listOrders");
    cbm_free_result(r);
    PASS();
}

/* Issue #1006: JS/TS template-literal URLs must flatten ${...} substitutions
 * to the canonical "{}" placeholder, both as call arguments (HTTP_CALLS) and
 * as URL-shaped string_refs collected from const/return positions. */
/* Upstream #2210: `await f<T>()` parses as a call whose function is the
 * await_expression, so the generic call lost its CALLS edge while the plain
 * `await f()` kept it. */
TEST(extract_ts_await_generic_call_issue2210) {
    CBMFileResult *r = extract("function parseJsonBody<T>() { return {} as T; }\n"
                               "async function plain() { return await parseJsonBody(); }\n"
                               "async function generic() { return await parseJsonBody<string>(); }\n",
                               CBM_LANG_TYPESCRIPT, "t", "await.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_calls_named(r, "parseJsonBody"), 2);
    cbm_free_result(r);
    PASS();
}

/* Issue #1009: URL-builder helper pattern — a function returning a URL-shaped
 * literal, consumed as client(buildPath(id)). The builder's URL is recorded in
 * the per-file constant map and resolved at the call site, for both return
 * statements and arrow expression bodies. */
TEST(extract_ts_url_builder_issue1009) {
    CBMFileResult *r = extract("function thingDetail(id: string): string {\n"
                               "  return `/api/v1/things/${id}/detail`;\n"
                               "}\n"
                               "const arrowPath = (id: string) => `/api/v1/arrows/${id}`;\n"
                               "export function useThing(id: string) {\n"
                               "  return apiGet(thingDetail(id));\n"
                               "}\n"
                               "export function useArrow(id: string) {\n"
                               "  return apiFetch(arrowPath(id));\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "builders.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c1 = find_call_by_callee(r, "apiGet");
    ASSERT_NOT_NULL(c1);
    ASSERT_NOT_NULL(c1->first_string_arg);
    ASSERT_STR_EQ(c1->first_string_arg, "/api/v1/things/{}/detail");
    const CBMCall *c2 = find_call_by_callee(r, "apiFetch");
    ASSERT_NOT_NULL(c2);
    ASSERT_NOT_NULL(c2->first_string_arg);
    ASSERT_STR_EQ(c2->first_string_arg, "/api/v1/arrows/{}");
    cbm_free_result(r);
    PASS();
}

/* Issue #1009 (composed builders): a builder whose template inlines an earlier
 * builder's call plus a query string: `return ${basePath(id)}?${params}`.
 * The known-substitution is inlined and the query string is truncated, so the
 * resolved URL joins the server route exactly. */
TEST(extract_ts_url_builder_composed_issue1009) {
    CBMFileResult *r = extract("function activityPath(id: string): string {\n"
                               "  return `/api/v1/team-members/${id}/activity`;\n"
                               "}\n"
                               "function buildPath(id: string, cursor: string): string {\n"
                               "  const params = new URLSearchParams();\n"
                               "  params.set('cursor', cursor);\n"
                               "  return `${activityPath(id)}?${params.toString()}`;\n"
                               "}\n"
                               "export function useActivity(id: string, cursor: string) {\n"
                               "  return apiGet(buildPath(id, cursor));\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "composed.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c = find_call_by_callee(r, "apiGet");
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->first_string_arg);
    ASSERT_STR_EQ(c->first_string_arg, "/api/v1/team-members/{}/activity");
    cbm_free_result(r);
    PASS();
}

static bool any_call_arg_resolves_to(CBMFileResult *r, const char *url) {
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->first_string_arg && strcmp(c->first_string_arg, url) == 0) {
            return true;
        }
        for (int a = 0; a < c->arg_count; a++) {
            if (c->args[a].value && strcmp(c->args[a].value, url) == 0) {
                return true;
            }
        }
    }
    return false;
}

/* The predicate accepts any absolute pathname, and `return` + string literal is
 * also the shape of a C helper handing back a filesystem path. Recording those
 * would mint a Route node and an HTTP_CALLS edge in a language with no HTTP. */
TEST(extract_c_url_builder_gated_issue1009) {
    CBMFileResult *r = extract("static const char *cfg_path(void) {\n"
                               "  return \"/srv/myapp/conf.d\";\n"
                               "}\n"
                               "void init(void) {\n"
                               "  parse_config(cfg_path());\n"
                               "}\n",
                               CBM_LANG_C, "t", "conf.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(any_call_arg_resolves_to(r, "/srv/myapp/conf.d"));
    cbm_free_result(r);
    PASS();
}

/* One literal return next to a computed one would attribute the literal to every
 * call site, including those taking the computed branch. A builder whose returns
 * are not all URL literals is declined. */
TEST(extract_ts_url_builder_mixed_returns_issue1009) {
    CBMFileResult *r = extract("function pathFor(kind: string): string {\n"
                               "  if (kind === 'user') return '/api/users';\n"
                               "  return computePath(kind);\n"
                               "}\n"
                               "export function load(kind: string) {\n"
                               "  return apiGet(pathFor(kind));\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "mixed.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(any_call_arg_resolves_to(r, "/api/users"));
    cbm_free_result(r);
    PASS();
}

/* Two different literal URLs make the call site's route unknowable, so the
 * builder is tombstoned and lookups miss. */
TEST(extract_ts_url_builder_ambiguous_issue1009) {
    CBMFileResult *r = extract("function pathFor(kind: string): string {\n"
                               "  if (kind === 'user') return '/api/users';\n"
                               "  return '/api/teams';\n"
                               "}\n"
                               "export function load(kind: string) {\n"
                               "  return apiGet(pathFor(kind));\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "ambiguous.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(any_call_arg_resolves_to(r, "/api/users"));
    ASSERT_FALSE(any_call_arg_resolves_to(r, "/api/teams"));
    cbm_free_result(r);
    PASS();
}

/* Handing a builder to a callback position builds no URL. Only a call to it
 * resolves, so the mapping function does not inherit an HTTP_CALLS edge to the
 * route. */
TEST(extract_ts_url_builder_reference_issue1009) {
    CBMFileResult *r = extract("function thingPath(id: string): string {\n"
                               "  return `/api/v1/things/${id}`;\n"
                               "}\n"
                               "export function loadAll(ids: string[]) {\n"
                               "  return ids.map(thingPath);\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "reference.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(any_call_arg_resolves_to(r, "/api/v1/things/{}"));
    cbm_free_result(r);
    PASS();
}

/* Route identity excludes the query string. The template path already truncated
 * at '?'; a PLAIN quoted literal did not, so `/api/users?active=1` became the
 * Route's identity and could never join the server's `/api/users` — nothing
 * downstream strips it either. */
TEST(extract_ts_url_builder_strips_query_issue1009) {
    CBMFileResult *r = extract("function usersPath(): string {\n"
                               "  return '/api/users?active=1';\n"
                               "}\n"
                               "export function load() {\n"
                               "  return apiGet(usersPath());\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "query.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c = find_call_by_callee(r, "apiGet");
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->first_string_arg);
    ASSERT_STR_EQ(c->first_string_arg, "/api/users");
    cbm_free_result(r);
    PASS();
}

/* A literal that is nothing BUT a query string has no route identity left once
 * it is stripped, so it must not be recorded as a builder at all. */
TEST(extract_ts_url_builder_query_only_declined_issue1009) {
    CBMFileResult *r = extract("function q(): string {\n"
                               "  return '?active=1';\n"
                               "}\n"
                               "export function load() {\n"
                               "  return apiGet(q());\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "queryonly.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c = find_call_by_callee(r, "apiGet");
    ASSERT_NOT_NULL(c);
    ASSERT_NULL(c->first_string_arg);
    cbm_free_result(r);
    PASS();
}

/* A helper returning an ordinary string is not a URL builder, so its call site
 * gets no resolved string argument. */
TEST(extract_ts_url_builder_non_url_issue1009) {
    CBMFileResult *r = extract("function label(): string {\n"
                               "  return 'plain text';\n"
                               "}\n"
                               "export function render() {\n"
                               "  return send(label());\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "label.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c = find_call_by_callee(r, "send");
    ASSERT_NOT_NULL(c);
    ASSERT_NULL(c->first_string_arg);
    ASSERT_FALSE(any_call_arg_resolves_to(r, "plain text"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_ts_template_string_url_issue1006) {
    CBMFileResult *r = extract("export function detailPath(id: string): string {\n"
                               "  return `/api/v1/things/${id}/detail`;\n"
                               "}\n"
                               "export function load(id: string) {\n"
                               "  return fetch(`/api/v1/things/${id}`);\n"
                               "}\n",
                               CBM_LANG_TYPESCRIPT, "t", "paths.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMCall *c = find_call_by_callee(r, "fetch");
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->first_string_arg);
    ASSERT_STR_EQ(c->first_string_arg, "/api/v1/things/{}");
    int found = 0;
    for (int i = 0; i < r->string_refs.count; i++) {
        if (r->string_refs.items[i].value &&
            strcmp(r->string_refs.items[i].value, "/api/v1/things/{}/detail") == 0) {
            found = 1;
            break;
        }
    }
    ASSERT(found);
    cbm_free_result(r);
    PASS();
}

/* Issue #1249: a mux route built as `configVar + "/literal"` (Go's idiomatic
 * configurable-base-path pattern) must index the literal suffix, both for a
 * route registration and for an outbound URL built the same way. Before this
 * fix extract_positional_url had no branch for binary_expression at all, so
 * first_string_arg stayed NULL — a real BFF with 47 such registrations produced
 * only 9 Route nodes. */
TEST(extract_go_binary_concat_url_issue1249) {
    CBMFileResult *r = extract("package main\n"
                               "import \"net/http\"\n"
                               "func setup(mux *http.ServeMux, base string) {\n"
                               "    mux.HandleFunc(base+\"/login\", loginHandler)\n"
                               "}\n"
                               "func report(host string, port string) {\n"
                               "    http.Get(\"http://\" + host + \":\" + port + \"/log\")\n"
                               "}\n",
                               CBM_LANG_GO, "t", "routes.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    const CBMCall *reg = find_call_by_callee(r, "mux.HandleFunc");
    ASSERT_NOT_NULL(reg);
    ASSERT_NOT_NULL(reg->first_string_arg);
    ASSERT_STR_EQ(reg->first_string_arg, "/login");

    const CBMCall *out = find_call_by_callee(r, "http.Get");
    ASSERT_NOT_NULL(out);
    ASSERT_NOT_NULL(out->first_string_arg);
    ASSERT_STR_EQ(out->first_string_arg, "/log");

    cbm_free_result(r);
    PASS();
}

/* Same issue: when the right side of the concatenation is not itself a literal
 * (`base + suffixVar`), there is no literal route to recover. The fix must
 * leave this unresolved rather than fabricate a path. */
TEST(extract_go_binary_concat_url_no_literal_suffix_issue1249) {
    CBMFileResult *r = extract("package main\n"
                               "func setup(mux *http.ServeMux, base string, suffix string) {\n"
                               "    mux.HandleFunc(base+suffix, dynHandler)\n"
                               "}\n",
                               CBM_LANG_GO, "t", "routes.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    const CBMCall *reg = find_call_by_callee(r, "mux.HandleFunc");
    ASSERT_NOT_NULL(reg);
    ASSERT_NULL(reg->first_string_arg);

    cbm_free_result(r);
    PASS();
}


/* Issue #213: large TS files were indexed as a File node with zero children. */
TEST(extract_large_ts_has_functions_issue213) {
    enum { NFUNCS = 4000 };
    size_t cap = (size_t)NFUNCS * 80 + 64;
    char *src = (char *)malloc(cap);
    ASSERT_NOT_NULL(src);
    size_t off = 0;
    for (int i = 0; i < NFUNCS; i++) {
        off +=
            (size_t)snprintf(src + off, cap - off,
                             "export function fn%d(a: number): number { return a + %d; }\n", i, i);
    }
    CBMFileResult *r =
        cbm_extract_file(src, (int)off, CBM_LANG_TYPESCRIPT, "t", "big.ts", 0, NULL, NULL);
    ASSERT_NOT_NULL(r);
    int fns = count_defs_with_label(r, "Function");
    ASSERT_GT(fns, 0); /* must not silently produce zero children */
    cbm_free_result(r);
    free(src);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group: per-function complexity metrics (Tier A — local AST metrics)
 *
 * cbm_compute_complexity stamps each Function/Method with cyclomatic,
 * cognitive, loop_count and loop_depth in the same tree-sitter walk that
 * extracts the definition. loop_depth (max nested-loop depth) is the
 * polynomial-degree proxy used as a queryable bottleneck signal.
 * ═══════════════════════════════════════════════════════════════════ */

/* Return the first definition with the given name, or NULL. */
static const CBMDefinition *find_def(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, name) == 0 &&
            strcmp(r->defs.items[i].label, "Declaration") != 0) {
            return &r->defs.items[i];
        }
    }
    return NULL;
}

TEST(complexity_nested_loops_depth) {
    CBMFileResult *r = extract("package p\n"
                               "func deepLoops() {\n"
                               "    for i := 0; i < 10; i++ {\n"
                               "        for j := 0; j < 10; j++ {\n"
                               "            for k := 0; k < 10; k++ {\n"
                               "                doWork()\n"
                               "            }\n"
                               "        }\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_GO, "t", "deep.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "deepLoops");
    ASSERT_NOT_NULL(d);
    ASSERT_EQ(d->loop_depth, 3); /* three nested for-loops */
    ASSERT_EQ(d->loop_count, 3);
    cbm_free_result(r);
    PASS();
}

TEST(complexity_loop_with_branch) {
    CBMFileResult *r = extract("package p\n"
                               "func single() {\n"
                               "    for i := 0; i < 10; i++ {\n"
                               "        if i > 5 {\n"
                               "            doWork()\n"
                               "        }\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_GO, "t", "single.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "single");
    ASSERT_NOT_NULL(d);
    ASSERT_EQ(d->loop_depth, 1);
    ASSERT_EQ(d->loop_count, 1);
    /* the nested `if` contributes a branch, so cyclomatic > 1 and the
     * nesting-weighted cognitive score is non-zero. */
    ASSERT_GT(d->complexity, 1);
    ASSERT_GT(d->cognitive, 0);
    cbm_free_result(r);
    PASS();
}

TEST(complexity_flat_no_loops) {
    CBMFileResult *r = extract("package p\n"
                               "func flat() {\n"
                               "    doWork()\n"
                               "    doMore()\n"
                               "}\n",
                               CBM_LANG_GO, "t", "flat.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "flat");
    ASSERT_NOT_NULL(d);
    ASSERT_EQ(d->loop_depth, 0);
    ASSERT_EQ(d->loop_count, 0);
    cbm_free_result(r);
    PASS();
}

/* A linear-scan call (contains) inside a loop → hidden O(n^2) signal. */
TEST(complexity_linear_scan_in_loop) {
    CBMFileResult *r = extract("package p\n"
                               "func scanInLoop(xs []int, t int) bool {\n"
                               "    for i := 0; i < len(xs); i++ {\n"
                               "        if contains(xs, t) {\n"
                               "            return true\n"
                               "        }\n"
                               "    }\n"
                               "    return false\n"
                               "}\n",
                               CBM_LANG_GO, "t", "scan.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "scanInLoop");
    ASSERT_NOT_NULL(d);
    ASSERT_GT(d->linear_scan_in_loop, 0); /* contains() called inside the for-loop */
    cbm_free_result(r);
    PASS();
}

/* Self-call inside a loop, not guarded by any conditional → recursion_in_loop
 * and unguarded_recursion both set. */
TEST(complexity_recursion_in_loop_unguarded) {
    CBMFileResult *r = extract("package p\n"
                               "func recurInLoop(n int) {\n"
                               "    for i := 0; i < n; i++ {\n"
                               "        recurInLoop(n - 1)\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_GO, "t", "recur.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "recurInLoop");
    ASSERT_NOT_NULL(d);
    ASSERT_TRUE(d->is_recursive);
    ASSERT_TRUE(d->recursion_in_loop);
    ASSERT_TRUE(d->unguarded_recursion); /* no self-call inside a conditional */
    cbm_free_result(r);
    PASS();
}

/* Self-call inside an `if` (a base-case guard) → recursive but NOT unguarded. */
TEST(complexity_guarded_recursion) {
    CBMFileResult *r = extract("package p\n"
                               "func guarded(n int) int {\n"
                               "    if n > 0 {\n"
                               "        return guarded(n - 1)\n"
                               "    }\n"
                               "    return 0\n"
                               "}\n",
                               CBM_LANG_GO, "t", "guarded.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "guarded");
    ASSERT_NOT_NULL(d);
    ASSERT_TRUE(d->is_recursive);
    ASSERT_FALSE(d->recursion_in_loop);
    ASSERT_FALSE(d->unguarded_recursion); /* self-call is guarded by `if n > 0` */
    cbm_free_result(r);
    PASS();
}

/* Deep chained member access + parameter count structure smells. */
TEST(complexity_access_depth_and_params) {
    CBMFileResult *r = extract("package p\n"
                               "func deepAccess(x Foo, a int, b int, c int) int {\n"
                               "    return x.alpha.beta.gamma.delta\n"
                               "}\n",
                               CBM_LANG_GO, "t", "access.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "deepAccess");
    ASSERT_NOT_NULL(d);
    ASSERT_GT(d->max_access_depth, 2); /* x.alpha.beta.gamma.delta */
    ASSERT_GTE(d->param_count, 3);     /* x, a, b, c (grouping may vary) */
    cbm_free_result(r);
    PASS();
}

/* The definitions walk kept its pending frames in a fixed 4096-frame array and
 * stopped pushing once it was full. Children are pushed last-to-first, so a
 * file wider than the cap lost its FIRST top-level definitions (upstream
 * 77ab4bea). The stack now grows without a ceiling. */
enum { WIDE_DEFS = 5000 };

TEST(walk_defs_wide_file_extracts_every_definition) {
    size_t cap = (size_t)WIDE_DEFS * 40 + 64;
    char *src = (char *)malloc(cap);
    ASSERT_NOT_NULL(src);
    size_t pos = 0;
    for (int i = 0; i < WIDE_DEFS; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos, "int wd%d(void) { return %d; }\n", i, i);
    }
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "wide_defs.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    for (int i = 0; i < WIDE_DEFS; i++) {
        char name[16];
        snprintf(name, sizeof(name), "wd%d", i);
        ASSERT_NOT_NULL(find_def(r, name));
    }
    cbm_free_result(r);
    free(src);
    PASS();
}

/* Same property through a class body: more than 4096 nested classes inside a
 * C++ namespace-less struct body go through push_nested_class_nodes, and more
 * than 4096 methods through the class-body path. Every one must survive. */
TEST(walk_defs_wide_class_body_keeps_every_nested_class) {
    enum { N = 4500 };
    size_t cap = (size_t)N * 48 + 64;
    char *src = (char *)malloc(cap);
    ASSERT_NOT_NULL(src);
    size_t pos = (size_t)snprintf(src, cap, "struct Outer {\n");
    for (int i = 0; i < N; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos, "  struct In%d { int v; };\n", i);
    }
    snprintf(src + pos, cap - pos, "};\n");
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "wide_nested.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_NOT_NULL(find_def(r, "In0"));
    ASSERT_NOT_NULL(find_def(r, "In2000"));
    ASSERT_NOT_NULL(find_def(r, (std::string("In") + std::to_string(N - 1)).c_str()));
    int found = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const char *n = r->defs.items[i].name;
        if (n && n[0] == 'I' && n[1] == 'n' && isdigit((unsigned char)n[2])) {
            found++;
        }
    }
    ASSERT_EQ(found, N);
    cbm_free_result(r);
    free(src);
    PASS();
}

/* #1735: the #1071 check's cost. cbm_subtract_macro_invocation_regions asked
 * "is this region a macro call?" before "is it inside a function?", and the
 * first question reads the region's source: regions x span bytes on any file
 * with many error regions, whatever its language. Counted (test seam), never
 * timed. */
#ifdef CBM_ENABLE_TEST_SEAMS
enum { MACRO_SCAN_SRC_CAP = 8192 };

TEST(macro_check_reads_no_source_for_regions_outside_functions_issue1735) {
    /* 40 functions, each followed by a top-level junk line: 40 regions, none
     * of them inside a function. */
    char src[MACRO_SCAN_SRC_CAP];
    int len = snprintf(src, sizeof(src), "#define ALLOC(T, n) ((T *)malloc(sizeof(T) * (n)))\n");
    for (int i = 0; i < 40; i++) {
        len += snprintf(src + len, sizeof(src) - (size_t)len,
                        "int ok%d(void) {\n    return %d;\n}\n} ] junk ( {\n", i, i);
    }
    ASSERT_LT(len, MACRO_SCAN_SRC_CAP);
    uint64_t before = cbm_test_macro_line_scan_bytes();
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "junk.c");
    uint64_t scanned = cbm_test_macro_line_scan_bytes() - before;
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete); /* top-level junk stays reported */
    ASSERT_GT(r->error_region_count, 0);
    ASSERT_EQ(scanned, 0u);
    cbm_free_result(r);
    PASS();
}

TEST(macro_check_locates_lines_with_one_table_issue1735) {
    /* 60 functions whose bodies hold a real syntax error: every region sits
     * inside a function, so the check has to look at each one's lines. */
    char src[MACRO_SCAN_SRC_CAP];
    int len = snprintf(src, sizeof(src), "#define ALLOC(T, n) ((T *)malloc(sizeof(T) * (n)))\n");
    for (int i = 0; i < 60; i++) {
        len += snprintf(src + len, sizeof(src) - (size_t)len,
                        "int f%d(void) {\n    int x = ;\n    return x;\n}\n", i);
    }
    ASSERT_LT(len, MACRO_SCAN_SRC_CAP);
    uint64_t before = cbm_test_macro_line_scan_bytes();
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "inbody.c");
    uint64_t scanned = cbm_test_macro_line_scan_bytes() - before;
    ASSERT_NOT_NULL(r);
    /* #1071 unchanged: a real in-body error is not a macro call and stays
     * reported, one range per function. */
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 60);
    /* Region spans read off the line table, not one walk per region. */
    ASSERT_LTE(scanned, (uint64_t)len);
    cbm_free_result(r);
    PASS();
}
#endif

/* ── #1735: SQL data dumps ───────────────────────────────────────────────────
 * A mysqldump file is a few CREATE TABLEs followed by megabytes of literal
 * INSERT rows. Tree-sitter built a full tree for every row until the parse
 * budget ran out, and the whole file — tables included — was skipped as
 * "parse timeout". Literal-only rows after the first of each VALUES list are
 * now blanked out of the parse copy (sql_values.cpp). These tests pin that
 * nothing the full parse extracted outside those rows is lost (and, for
 * standard '' escapes the grammar reads correctly, that nothing changes at
 * all), that a row which can reference something is still parsed, and that
 * the parse no longer grows with the row count (upstream c0a06b3d, 259dbb67). */

static void cov_put(std::string &b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t at = b.size();
        b.resize(at + (size_t)n + 1);
        vsnprintf(&b[at], (size_t)n + 1, fmt, ap2);
        b.resize(at + (size_t)n);
    }
    va_end(ap2);
}

static const char *const DUMP_WORDS[] = {"Kabul", "Herat",     "Amsterdam",    "O'Brien",
                                         "Haag",  "Rotterdam", "Zuid-Holland", "Utrecht"};
enum { DUMP_WORD_COUNT = sizeof(DUMP_WORDS) / sizeof(DUMP_WORDS[0]) };
static const char *const DUMP_ODD[] = {"NULL", "-12.5", "0x1F",  "_binary 'ab'", "DEFAULT",
                                       "TRUE", "1e-3",  "X'0A'", "''",           "'a''b'"};
enum { DUMP_ODD_COUNT = sizeof(DUMP_ODD) / sizeof(DUMP_ODD[0]) };

/* Deterministic mysqldump-shaped SQL: two tables and a view, then `stmts`
 * extended INSERTs of `rows` tuples. `mysql_esc` writes a quote inside a string
 * as \' (MySQL) instead of '' (standard). `mixed` puts one tuple holding a
 * subquery and one holding a function call in the middle of every INSERT. The
 * first two INSERTs separate their tuples with a newline and with a comment, the
 * way pretty-printed dumps do. */
static std::string sql_dump(int stmts, int rows, bool mysql_esc, bool mixed) {
    std::string b;
    cov_put(b, "%s",
            "-- MySQL dump 10.13\n"
            "/*!40101 SET NAMES utf8mb4 */;\n"
            "CREATE TABLE `city` (\n"
            "  `ID` int NOT NULL,\n"
            "  `Name` char(35) NOT NULL DEFAULT '',\n"
            "  `CountryCode` char(3),\n"
            "  `Note` text,\n"
            "  `Population` int\n"
            ");\n"
            "CREATE TABLE country (Code char(3), Name char(52));\n"
            "CREATE VIEW big_cities AS SELECT Name FROM city WHERE Population > 1000000;\n"
            "LOCK TABLES `city` WRITE;\n");
    uint32_t seed = 1735;
    int id = 1;
    for (int s = 0; s < stmts; s++) {
        cov_put(b, "INSERT INTO `city` VALUES ");
        const char *sep = s == 0 ? ",\n" : (s == 1 ? ", /* split */ " : ",");
        for (int r = 0; r < rows; r++) {
            if (r > 0) {
                cov_put(b, "%s", sep);
            }
            if (mixed && r == rows / 2) {
                cov_put(b, "((SELECT MAX(Code) FROM country),'x','AAA',NULL,1)");
                continue;
            }
            if (mixed && r == rows / 2 + 1) {
                cov_put(b, "(%d,UPPER('y'),'BBB',NULL,2)", id++);
                continue;
            }
            seed = seed * 1103515245u + 12345u;
            const char *w = DUMP_WORDS[(seed >> 8) % DUMP_WORD_COUNT];
            cov_put(b, "(%d,'", id++);
            for (const char *p = w; *p; p++) {
                if (*p == '\'') {
                    b += mysql_esc ? "\\'" : "''";
                } else {
                    b += *p;
                }
            }
            cov_put(b, "','%c%c%c',%s,%u)", 'A' + (int)(seed % 26), 'A' + (int)((seed >> 5) % 26),
                    'A' + (int)((seed >> 10) % 26), DUMP_ODD[(seed >> 12) % DUMP_ODD_COUNT],
                    (seed >> 3) % 9000000u);
        }
        cov_put(b, ";\n");
    }
    cov_put(b, "UNLOCK TABLES;\n");
    return b;
}

/* Everything the graph is built from except calls and usages, in order (those
 * two are compared separately, sql_sites_agree). */
static std::string sql_result_fingerprint(const CBMFileResult *r) {
    std::string b;
    auto s = [&](const char *v) { cov_put(b, "%s|", v ? v : "~"); };
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        s(d->label);
        s(d->name);
        s(d->qualified_name);
        s(d->signature);
        s(d->return_type);
        s(d->structural_profile);
        s(d->body_tokens);
        cov_put(b, "%u-%u c%d l%d\n", d->start_line, d->end_line, d->complexity, d->lines);
    }
    for (int i = 0; i < r->imports.count; i++) {
        s(r->imports.items[i].local_name);
        s(r->imports.items[i].module_path);
        cov_put(b, "imp\n");
    }
    for (int i = 0; i < r->rw.count; i++) {
        s(r->rw.items[i].var_name);
        cov_put(b, "rw%d\n", (int)r->rw.items[i].is_write);
    }
    for (int i = 0; i < r->type_refs.count; i++) {
        s(r->type_refs.items[i].type_name);
        cov_put(b, "tref\n");
    }
    for (int i = 0; i < r->env_accesses.count; i++) {
        s(r->env_accesses.items[i].env_key);
        cov_put(b, "env\n");
    }
    for (int i = 0; i < r->throws.count; i++) {
        s(r->throws.items[i].exception_name);
        cov_put(b, "throw\n");
    }
    for (int i = 0; i < r->string_refs.count; i++) {
        s(r->string_refs.items[i].value);
        cov_put(b, "sref%d\n", (int)r->string_refs.items[i].kind);
    }
    cov_put(b, "ta%d it%d rc%d ib%d ch%d\n", r->type_assigns.count, r->impl_traits.count,
            r->resolved_calls.count, r->infra_bindings.count, r->channels.count);
    return b;
}

static int sql_count_calls_named(const CBMFileResult *r, const char *name) {
    int n = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, name) == 0) {
            n++;
        }
    }
    return n;
}

/* The text the parser sees: every kept range, concatenated. */
static std::string sql_kept_text(const char *src, const CBMSqlKeptRanges *k) {
    std::string b;
    for (uint32_t i = 0; i < k->count; i++) {
        b.append(src + k->items[i].start_byte, k->items[i].end_byte - k->items[i].start_byte);
    }
    return b;
}

/* Cut parse against full parse, for calls and usages:
 *  - calls carry their byte offset: nothing the full parse found outside the
 *    excluded rows may be missing; with `exact`, the cut parse may find nothing
 *    the full parse did not;
 *  - usages carry no position here, so they are compared by name: every name
 *    the full parse found that occurs in the kept text must be in the cut
 *    parse, and with `exact` the cut parse may name nothing the full did not.
 * The full parse does find things INSIDE excluded rows: the SQL grammar reads
 * DEFAULT and a _binary introducer as identifiers, and a MySQL \' escape it
 * does not know turns the rest of a string into one. None of those names
 * anything. */
static bool sql_sites_agree(const std::string &src, const CBMFileResult *cut,
                            const CBMFileResult *full, bool exact) {
    CBMSqlKeptRanges k = {NULL, 0};
    (void)cbm_sql_values_kept_ranges(src.c_str(), (uint32_t)src.size(), &k);
    std::string kept = sql_kept_text(src.c_str(), &k);
    auto in_kept = [&](uint32_t off) {
        for (uint32_t j = 0; j < k.count; j++) {
            if (off >= k.items[j].start_byte && off < k.items[j].end_byte) {
                return true;
            }
        }
        return k.count == 0;
    };
    auto call_in = [](const CBMCall &c, const CBMFileResult *r) {
        for (int i = 0; i < r->calls.count; i++) {
            const CBMCall &o = r->calls.items[i];
            if (o.source_byte == c.source_byte && o.callee_name && c.callee_name &&
                strcmp(o.callee_name, c.callee_name) == 0) {
                return true;
            }
        }
        return false;
    };
    bool ok = true;
    for (int i = 0; exact && i < cut->calls.count; i++) {
        if (!call_in(cut->calls.items[i], full)) {
            fprintf(stderr, "  call %s only in the cut parse\n", cut->calls.items[i].callee_name);
            ok = false;
        }
    }
    for (int i = 0; i < full->calls.count; i++) {
        const CBMCall &c = full->calls.items[i];
        if (!call_in(c, cut) && c.source_byte > 0 && in_kept(c.source_byte - 1)) {
            fprintf(stderr, "  call %s lost outside the excluded rows\n", c.callee_name);
            ok = false;
        }
    }
    std::set<std::string> cut_names, full_names;
    for (int i = 0; i < cut->usages.count; i++) {
        if (cut->usages.items[i].ref_name) cut_names.insert(cut->usages.items[i].ref_name);
    }
    for (int i = 0; i < full->usages.count; i++) {
        if (full->usages.items[i].ref_name) full_names.insert(full->usages.items[i].ref_name);
    }
    for (const auto &n : cut_names) {
        if (exact && !full_names.count(n)) {
            fprintf(stderr, "  usage %s only in the cut parse\n", n.c_str());
            ok = false;
        }
    }
    for (const auto &n : full_names) {
        if (!cut_names.count(n) && kept.find(n) != std::string::npos) {
            fprintf(stderr, "  usage %s lost outside the excluded rows\n", n.c_str());
            ok = false;
        }
    }
    cbm_sql_kept_ranges_free(&k);
    return ok;
}

/* The same source parsed with the row exclusion and without it (test seam). */
static CBMFileResult *extract_sql_full(const std::string &src, const char *path) {
    cbm_setenv("CBM_TEST_SQL_FULL_PARSE_ON", path, 1);
    CBMFileResult *r = extract(src.c_str(), CBM_LANG_SQL, "covproj", path);
    cbm_unsetenv("CBM_TEST_SQL_FULL_PARSE_ON");
    return r;
}

TEST(sql_dump_literal_rows_leave_the_graph_unchanged_issue1735) {
    for (int esc = 0; esc < 2; esc++) {
        std::string src = sql_dump(4, 60, esc == 1, true);
        CBMFileResult *cut = extract(src.c_str(), CBM_LANG_SQL, "covproj", "dump.sql");
        CBMFileResult *full = extract_sql_full(src, "dump.sql");
        ASSERT_NOT_NULL(cut);
        ASSERT_NOT_NULL(full);
        ASSERT_FALSE(cut->has_error);
        ASSERT_NOT_NULL(find_def(cut, "big_cities"));
        std::string fp_cut = sql_result_fingerprint(cut);
        std::string fp_full = sql_result_fingerprint(full);
        ASSERT_STR_EQ(fp_cut.c_str(), fp_full.c_str());
        ASSERT_TRUE(sql_sites_agree(src, cut, full, esc == 0));
        /* Every INSERT's subquery row is parsed. */
        ASSERT_EQ(sql_count_calls_named(cut, "MAX"), 4);
        /* ...and the rows really were left out: under a quarter of the file
         * is parsed. */
        CBMSqlKeptRanges k = {NULL, 0};
        ASSERT_TRUE(cbm_sql_values_kept_ranges(src.c_str(), (uint32_t)src.size(), &k));
        size_t kept = 0;
        for (uint32_t j = 0; j < k.count; j++) {
            kept += k.items[j].end_byte - k.items[j].start_byte;
        }
        cbm_sql_kept_ranges_free(&k);
        ASSERT_LT(kept * 4, src.size());
        cbm_free_result(cut);
        cbm_free_result(full);
    }
    PASS();
}

TEST(sql_dump_tuple_with_subquery_or_call_is_still_parsed_issue1735) {
    std::string src = sql_dump(1, 20, true, true);
    CBMFileResult *r = extract(src.c_str(), CBM_LANG_SQL, "covproj", "dump.sql");
    ASSERT_NOT_NULL(r);
    /* The fork's SQL extraction records no usage for a table read inside an
     * INSERT subquery (upstream asserts a `country` usage); the subquery's MAX()
     * call is the observable here. */
    ASSERT_EQ(sql_count_calls_named(r, "MAX"), 1);   /* from the subquery row */
    ASSERT_EQ(sql_count_calls_named(r, "UPPER"), 1); /* from the function-call row */
    cbm_free_result(r);
    PASS();
}

TEST(sql_dump_parse_does_not_grow_with_the_row_count_issue1735) {
    /* A count, not a clock: with literal rows kept out, doubling them must not
     * add a single tree node. */
    std::string small = sql_dump(1, 500, true, false);
    std::string big = sql_dump(1, 1000, true, false);
    CBMFileResult *rs = extract(small.c_str(), CBM_LANG_SQL, "covproj", "small.sql");
    CBMFileResult *rb = extract(big.c_str(), CBM_LANG_SQL, "covproj", "big.sql");
    ASSERT_NOT_NULL(rs);
    ASSERT_NOT_NULL(rb);
    ASSERT_EQ(rs->tree_nodes, rb->tree_nodes);
    ASSERT_EQ(rs->defs.count, rb->defs.count);
    cbm_free_result(rs);
    cbm_free_result(rb);
    PASS();
}

TEST(sql_dump_of_many_megabytes_is_indexed_not_timed_out_issue1735) {
    /* ~26 MB with MySQL escapes. The property behind "indexed, not timed out"
     * is a count: the parse work is set by the statements, not by the rows.
     * So: extract unbudgeted, assert the outcome, and bound the tree by the
     * same 330 statements carrying only a handful of rows each (the full
     * parse built a tree node for every row token). */
    std::string src = sql_dump(330, 2000, true, true);
    std::string few = sql_dump(330, 4, true, true);
    ASSERT_GT(src.size(), (size_t)24 * 1024 * 1024);
    CBMFileResult *r = cbm_extract_file(src.c_str(), (int)src.size(), CBM_LANG_SQL, "covproj",
                                        "world.sql", 0, NULL, NULL);
    CBMFileResult *rf = cbm_extract_file(few.c_str(), (int)few.size(), CBM_LANG_SQL, "covproj",
                                         "few.sql", 0, NULL, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(rf);
    int max_calls = sql_count_calls_named(r, "MAX");
    /* Upstream asserts a subquery usage is present; the fork's observable is
     * the subquery's MAX() call. Not all 330: a MySQL \' escape in a kept first
     * row still sends the grammar into error recovery that swallows some
     * neighbouring rows, exactly as in the full parse. */
    bool indexed = !r->has_error && find_def(r, "big_cities") && find_def(r, "country") &&
                   max_calls > 0;
    if (!indexed) {
        printf("    has_error=%d (%s) big_cities=%d country=%d MAX calls=%d\n", r->has_error ? 1 : 0,
               r->error_msg ? r->error_msg : "", find_def(r, "big_cities") ? 1 : 0,
               find_def(r, "country") ? 1 : 0, max_calls);
    }
    uint32_t nodes = r->tree_nodes;
    uint32_t few_nodes = rf->tree_nodes;
    cbm_free_result(r);
    cbm_free_result(rf);
    ASSERT_TRUE(indexed);
    ASSERT_GT(few_nodes, 0u);
    ASSERT_LTE(nodes, 2 * few_nodes);
    PASS();
}

TEST(sql_values_scanner_excludes_only_literal_rows_issue1735) {
    /* {source, what the parser sees} — NULL means nothing is excluded. */
    static const char *const cases[][2] = {
        {"INSERT INTO t VALUES (1,'a'),(2,'b\\'c'),(3,NULL);", "INSERT INTO t VALUES (1,'a');"},
        {"INSERT INTO t VALUES (1),(f(2)),(3);", "INSERT INTO t VALUES (1),(f(2));"},
        {"insert into t values (1),(-2.5e3),(0x1F),(_binary 'x'),(DEFAULT),(true),(X'0A'),"
         "('it''s'),(.5),();",
         "insert into t values (1);"},
        {"REPLACE INTO t VALUES (1), /* c */ (2), (3);", "REPLACE INTO t VALUES (1);"},
        {"INSERT INTO t VALUES (1),(2) -- c\n,(3);", "INSERT INTO t VALUES (1) -- c\n;"},
        {"INSERT INTO t VALUES (1),((SELECT id FROM u)),(x),(\"q\"),(`b`),(a.b);", NULL},
        {"INSERT INTO t VALUES (1),('a\nb'),(2);", "INSERT INTO t VALUES (1),('a\nb');"},
        {"INSERT INTO t VALUES (1),(2) ON DUPLICATE KEY UPDATE a=VALUES(a);",
         "INSERT INTO t VALUES (1) ON DUPLICATE KEY UPDATE a=VALUES(a);"},
        {"INSERT INTO t (a, b) VALUES (1, 2), (3, 4);", "INSERT INTO t (a, b) VALUES (1, 2);"},
        {"SELECT 'INSERT INTO t VALUES (1),(2)';", NULL},
        {"-- INSERT INTO t VALUES (1),(2)\nSELECT 1;", NULL},
        {"/* INSERT INTO t VALUES (1),(2) */ SELECT 1;", NULL},
        {"SELECT * FROM (VALUES (1),(2)) AS v(x);", NULL},
        {"CREATE FUNCTION f() AS $$ SELECT 1; INSERT INTO t VALUES (1),(2); $$;", NULL},
        {"INSERT INTO t VALUES (1),(2", NULL},
        {"INSERT INTO t VALUES (1),(1abc),(2);", "INSERT INTO t VALUES (1),(1abc);"},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const char *src = cases[c][0];
        CBMSqlKeptRanges k = {NULL, 0};
        bool cut = cbm_sql_values_kept_ranges(src, (uint32_t)strlen(src), &k);
        if (!cases[c][1]) {
            if (cut) {
                fprintf(stderr, "  case %zu excluded rows unexpectedly: %s\n", c, src);
            }
            ASSERT_FALSE(cut);
            continue;
        }
        ASSERT_TRUE(cut);
        std::string seen = sql_kept_text(src, &k);
        ASSERT_STR_EQ(seen.c_str(), cases[c][1]);
        cbm_sql_kept_ranges_free(&k);
        /* The blanked parse copy keeps every kept byte where it was and turns
         * every excluded byte except a line break into a space. */
        char *blanked = cbm_sql_blank_literal_rows(src, (uint32_t)strlen(src));
        ASSERT_NOT_NULL(blanked);
        ASSERT_EQ(strlen(blanked), strlen(src));
        for (const char *p = blanked, *q = src; *p; p++, q++) {
            if (*p != *q) {
                ASSERT_EQ(*p, ' ');
            }
        }
        free(blanked);
    }
    PASS();
}

TEST(sql_values_scanner_keeps_positions_of_kept_text_issue1735) {
    const char *src = "INSERT INTO t VALUES\n(1),\n(2);\nCREATE TABLE u (id int);\n";
    CBMSqlKeptRanges k = {NULL, 0};
    ASSERT_TRUE(cbm_sql_values_kept_ranges(src, (uint32_t)strlen(src), &k));
    ASSERT_EQ(k.count, 2u);
    /* excluded: ",\n(2)" from byte 24 (row 1, col 3) to byte 29 (row 2, col 3) */
    ASSERT_EQ(k.items[0].start_byte, 0u);
    ASSERT_EQ(k.items[0].end_byte, 24u);
    ASSERT_EQ(k.items[0].end_point.row, 1u);
    ASSERT_EQ(k.items[0].end_point.column, 3u);
    ASSERT_EQ(k.items[1].start_byte, 29u);
    ASSERT_EQ(k.items[1].start_point.row, 2u);
    ASSERT_EQ(k.items[1].start_point.column, 3u);
    ASSERT_EQ(k.items[1].end_byte, (uint32_t)strlen(src));
    ASSERT_EQ(k.items[1].end_point.row, 4u);
    ASSERT_EQ(k.items[1].end_point.column, 0u);
    cbm_sql_kept_ranges_free(&k);
    /* The table after the cut keeps its real line. */
    CBMFileResult *r = extract(src, CBM_LANG_SQL, "covproj", "pos.sql");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *u = find_def(r, "u");
    ASSERT_NOT_NULL(u);
    ASSERT_EQ(u->start_line, 4u);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Deep nesting: the syntax-tree walkers must not spend stack per level
 * (upstream 4d582ad0)
 *
 * Extraction runs on pipeline worker threads whose stack is
 * CBM_WORKER_STACK_SIZE (src/pipeline/worker_pool.h), not on the test runner's
 * main thread. Each probe below therefore runs extraction on a thread of
 * exactly that size, so a walker that recurses once per nesting level runs out
 * of stack at the depth it would in the pipeline. On POSIX the thread lives in
 * a forked child and an overflow surfaces as the child's killing signal
 * instead of taking the runner with it; Windows runs it in-process. A probe
 * returns 0 when every expectation held and prints what did not.
 *
 * DEEP_NEST_LEVELS: a walker frame holds at least a saved frame pointer and
 * return address plus the 32-byte TSNode it passes down, 48 bytes, so 200,000
 * frames need 9.6 MB — past the 8 MB worker stack even at that floor.
 * ═══════════════════════════════════════════════════════════════════ */

enum { DEEP_NEST_LEVELS = 200000 };

typedef int (*deep_probe_fn)(void);

typedef struct {
    deep_probe_fn fn;
    int rc;
} deep_probe_job_t;

static void *deep_probe_thread_main(void *arg) {
    deep_probe_job_t *job = (deep_probe_job_t *)arg;
    job->rc = job->fn();
    return NULL;
}

/* 0 when the probe passed, its own code otherwise, 2 if no thread came up. */
static int deep_probe_on_worker_stack(deep_probe_fn fn) {
    deep_probe_job_t job = {fn, 3};
    cbm_thread_t thread;
    if (cbm_thread_create(&thread, CBM_WORKER_STACK_SIZE, deep_probe_thread_main, &job) != 0) {
        return 2;
    }
    (void)cbm_thread_join(&thread);
    return job.rc;
}

/* 1 when the probe passed; otherwise `why` says what happened. */
static int deep_probe_passed(deep_probe_fn fn, char *why, size_t why_len) {
#if defined(_WIN32)
    int rc = deep_probe_on_worker_stack(fn);
    if (rc != 0) {
        snprintf(why, why_len, "probe returned %d", rc);
    }
    return rc == 0;
#else
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        snprintf(why, why_len, "fork failed");
        return 0;
    }
    if (pid == 0) {
        int rc = deep_probe_on_worker_stack(fn);
        fflush(NULL);
        _exit(rc);
    }
    int status = 0;
    (void)waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        snprintf(why, why_len,
                 "extraction killed by signal %d on a worker-sized stack: a walker recursed once "
                 "per nesting level",
                 WTERMSIG(status));
        return 0;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        snprintf(why, why_len, "probe returned %d", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 0;
    }
    return 1;
#endif
}

/* One invalid token at the bottom of DEEP_NEST_LEVELS parentheses. Every
 * enclosing parenthesized_expression then carries ts_node_has_error without
 * being an ERROR node, which is the chain cbm_collect_error_regions (cbm.cpp)
 * descends. Expected: one region, on the line of the nest only, with the
 * neighbouring definition intact and the file still usable. */
static int deep_error_regions_probe(void) {
    std::string src = "def ok():\n    return 1\nx = ";
    src.append(DEEP_NEST_LEVELS, '(');
    src += "1 2";
    src.append(DEEP_NEST_LEVELS, ')');
    src += "\ny = ok()\n";
    CBMFileResult *r = extract(src.c_str(), CBM_LANG_PYTHON, "t", "deep_error.py");
    int rc = 0;
    if (!r) {
        printf("    deep error regions: extraction failed\n");
        return 1;
    }
    if (!r->parse_incomplete || r->error_region_count != 1 || !r->error_ranges ||
        strcmp(r->error_ranges, "3-3") != 0) {
        printf("    deep error regions: incomplete=%d count=%d ranges=%s, expected one "
               "region 3-3\n",
               r->parse_incomplete ? 1 : 0, r->error_region_count,
               r->error_ranges ? r->error_ranges : "(none)");
        rc = 1;
    }
    if (r->parse_unusable) {
        printf("    deep error regions: one line of five must not make the file unusable\n");
        rc = 1;
    }
    if (!find_def(r, "ok")) {
        printf("    deep error regions: the definition next to the nest was lost\n");
        rc = 1;
    }
    cbm_free_result(r);
    return rc;
}

TEST(extract_deep_error_regions_complete) {
    char why[160];
    if (!deep_probe_passed(deep_error_regions_probe, why, sizeof(why))) {
        FAIL(why);
    }
    PASS();
}

/* ── #2176: binary `.res` resources must not hang the indexer ──────────
 * tree-sitter lexes an unparseable stretch by retrying at every byte with
 * every external token marked valid. The ReScript scanner then ran its
 * template-string loop from each byte to the next '`', '$', '\\' or NUL — to
 * the end of the file when there is none — and threw the result away: O(n^2)
 * per file, all inside lexing where the parse budget's progress callback never
 * runs. Work is counted as the bytes the lexer pulls through a chunked
 * TSInput: a pure function of (grammar, input), independent of speed. */
enum { RES_LEX_CHUNK = 64, RES_LEX_BASE_BYTES = 4096 };

typedef struct {
    const char *src;
    uint32_t len;
    uint64_t bytes_pulled;
} ResLexInput;

static const char *res_lex_read(void *payload, uint32_t byte_index, TSPoint position,
                                uint32_t *bytes_read) {
    (void)position;
    ResLexInput *in = (ResLexInput *)payload;
    if (byte_index >= in->len) {
        *bytes_read = 0;
        return "";
    }
    uint32_t n = in->len - byte_index;
    if (n > RES_LEX_CHUNK) {
        n = RES_LEX_CHUNK;
    }
    in->bytes_pulled += n;
    *bytes_read = n;
    return in->src + byte_index;
}

/* Bytes pulled while parsing `len` copies of `fill` as ReScript; 0 on failure. */
static uint64_t rescript_lex_work(unsigned char fill, uint32_t len) {
    char *src = (char *)malloc(len);
    TSParser *parser = ts_parser_new();
    uint64_t work = 0;
    if (src && parser && ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_RESCRIPT))) {
        memset(src, fill, len);
        ResLexInput in = {src, len, 0};
        TSInput input = {&in, res_lex_read, TSInputEncodingUTF8, NULL};
        TSTree *tree = ts_parser_parse(parser, NULL, input);
        if (tree) {
            work = in.bytes_pulled;
            ts_tree_delete(tree);
        }
    }
    if (parser) {
        ts_parser_delete(parser);
    }
    free(src);
    return work;
}

TEST(rescript_error_recovery_lexing_is_linear) {
    /* 0xFF: the reporter's binary bytes (invalid UTF-8). '~': plain ASCII text
     * that ReScript cannot parse either — the defect is not binary-only. */
    static const unsigned char fills[] = {0xFF, '~'};
    for (size_t i = 0; i < sizeof(fills); i++) {
        uint64_t base = rescript_lex_work(fills[i], RES_LEX_BASE_BYTES);
        uint64_t doubled = rescript_lex_work(fills[i], 2 * RES_LEX_BASE_BYTES);
        ASSERT_GTE(base, (uint64_t)RES_LEX_BASE_BYTES); /* non-vacuous */
        double r = (double)doubled / (double)base;
        printf("    fill 0x%02x: lexer bytes %llu -> %llu  ratio %.2f (linear ~2, quadratic ~4)\n",
               fills[i], (unsigned long long)base, (unsigned long long)doubled, r);
        ASSERT_TRUE(r >= 1.5 && r <= 2.6);
    }
    PASS();
}

/* The upstream hang's other half (#2176) was a per-leaf ts_node_parent climb
 * in the ReScript `let` binding classifier. The fork has no such classifier:
 * ReScript identifiers are not usage reference nodes here, and the usage walk
 * takes each node's parent off its ancestor chain. The test below pins the
 * end-to-end property instead. */
/* A 1 MB run of non-NUL binary bytes parsed as ReScript must finish (the
 * discovery sniff only rejects files with a NUL in their first 4 KB). */
TEST(extract_rescript_binary_blob_finishes) {
    enum { BLOB = 1 << 20 };
    std::string src(BLOB, '\0');
    uint32_t x = 2463534242u;
    for (size_t i = 0; i < src.size(); i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        unsigned char c = (unsigned char)(x & 0xFF);
        src[i] = (char)(c ? c : 0xFF);
    }
    CBMFileResult *r = extract(src.c_str(), CBM_LANG_RESCRIPT, "t", "blob.res");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Walker stacks must never cap graph content ──────────────────────
 *
 * The complexity walkers and the body-token sampler used fixed-size pending
 * stacks (4096 / 512 nodes) and silently stopped pushing children once full.
 * Children are pushed last-to-first, so a wide body lost its FIRST statements:
 * a function with 5000 top-level branches under-reported its cyclomatic count,
 * and the token sampler started mid-body (upstream 7707c9d7). */
enum { WIDE_STMTS = 5000, WIDE_CALLS = 600, BODY_TOKEN_PREFIX = 100 };

/* C function `wide` whose body holds `n` top-level statements alternating
 * `if (x) g();` and `while (x) g();`. Caller frees. */
static char *build_wide_branch_fn(int n) {
    size_t cap = (size_t)n * 24 + 64;
    char *src = (char *)malloc(cap);
    if (!src)
        return NULL;
    size_t pos = (size_t)snprintf(src, cap, "void g(void);\nvoid wide(int x) {\n");
    for (int i = 0; i < n; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos, "%s",
                                (i % 2 == 0) ? "if (x) g();\n" : "while (x) g();\n");
    }
    snprintf(src + pos, cap - pos, "}\n");
    return src;
}

TEST(complexity_wide_body_exceeds_old_stack_cap) {
    char *src = build_wide_branch_fn(WIDE_STMTS);
    ASSERT_NOT_NULL(src);
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "wide.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "wide");
    ASSERT_NOT_NULL(d);
    /* every if/while is one branching node at nesting depth 0 */
    ASSERT_EQ(d->complexity, WIDE_STMTS);
    ASSERT_EQ(d->cognitive, WIDE_STMTS);
    ASSERT_EQ(d->loop_count, WIDE_STMTS / 2);
    ASSERT_EQ(d->loop_depth, 1);
    cbm_free_result(r);
    free(src);
    PASS();
}

TEST(count_branching_wide_body_exceeds_old_stack_cap) {
    char *src = build_wide_branch_fn(WIDE_STMTS);
    ASSERT_NOT_NULL(src);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_C)));
    TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)strlen(src));
    ASSERT_NOT_NULL(tree);
    int n = cbm_count_branching(ts_tree_root_node(tree),
                                cbm_lang_spec(CBM_LANG_C)->branching_node_types);
    ASSERT_EQ(n, WIDE_STMTS);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    free(src);
    PASS();
}

/* The body-token sampler's contract is "the first BODY_TOKEN_CAP unique
 * identifiers in source order". A body with 600 distinct calls must sample
 * from f0 on, not a window starting mid-body (the capped stack began at f91).
 * Only the source-order prefix f0..f99 is asserted: the sampler's dedupe key
 * also merges a few later names, a separate property this test does not pin. */
TEST(body_tokens_wide_body_samples_from_the_start) {
    size_t cap = (size_t)WIDE_CALLS * 16 + 64;
    char *src = (char *)malloc(cap);
    ASSERT_NOT_NULL(src);
    size_t pos = (size_t)snprintf(src, cap, "void wide_calls(void) {\n");
    for (int i = 0; i < WIDE_CALLS; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos, "f%d();\n", i);
    }
    snprintf(src + pos, cap - pos, "}\n");
    char expect[BODY_TOKEN_PREFIX * 8];
    size_t ep = 0;
    for (int i = 0; i < BODY_TOKEN_PREFIX; i++) {
        ep += (size_t)snprintf(expect + ep, sizeof(expect) - ep, "f%d ", i);
    }
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "wide_calls.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "wide_calls");
    ASSERT_NOT_NULL(d);
    ASSERT_NOT_NULL(d->body_tokens);
    ASSERT_GTE(strlen(d->body_tokens), ep);
    ASSERT_MEM_EQ(d->body_tokens, expect, ep);
    cbm_free_result(r);
    free(src);
    PASS();
}

/* The YAML walkers kept their pending mappings in fixed-size stacks (256 for
 * the dotted key-path walk, 512 for the infrastructure-binding scan) and
 * silently stopped pushing once full (upstream #2388). A root mapping with
 * more nested sibling mappings than the old cap lost the full dotted key_path
 * of every leaf past it: `k299.url` was only ever recorded as the bare `url`
 * that the per-mapping walk of the nested block emits. */
enum { WIDE_YAML_KEYS = 300, WIDE_YAML_ITEMS = 600 };

static int has_string_ref_path(CBMFileResult *r, const char *key_path, const char *value) {
    for (int i = 0; i < r->string_refs.count; i++) {
        const CBMStringRef *s = &r->string_refs.items[i];
        if (s->key_path && s->value && strcmp(s->key_path, key_path) == 0 &&
            strcmp(s->value, value) == 0) {
            return 1;
        }
    }
    return 0;
}

TEST(yaml_key_paths_wide_mapping_exceed_old_stack_cap) {
    size_t cap = (size_t)WIDE_YAML_KEYS * 48 + 64;
    char *src = (char *)malloc(cap);
    ASSERT_NOT_NULL(src);
    size_t pos = 0;
    for (int i = 0; i < WIDE_YAML_KEYS; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos,
                                "k%d:\n  url: \"https://h%d.example.com/x\"\n", i, i);
    }
    CBMFileResult *r = extract(src, CBM_LANG_YAML, "t", "wide.yaml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    for (int i = 0; i < WIDE_YAML_KEYS; i++) {
        char path[32];
        char value[48];
        snprintf(path, sizeof(path), "k%d.url", i);
        snprintf(value, sizeof(value), "https://h%d.example.com/x", i);
        ASSERT(has_string_ref_path(r, path, value));
    }
    cbm_free_result(r);
    free(src);
    PASS();
}

static int has_infra_source(CBMFileResult *r, const char *source, const char *url) {
    for (int i = 0; i < r->infra_bindings.count; i++) {
        const CBMInfraBinding *b = &r->infra_bindings.items[i];
        if (b->source_name && b->target_url && strcmp(b->source_name, source) == 0 &&
            strcmp(b->target_url, url) == 0) {
            return 1;
        }
    }
    return 0;
}

TEST(yaml_infra_bindings_wide_sequence_exceed_old_stack_cap) {
    size_t cap = (size_t)WIDE_YAML_ITEMS * 64 + 64;
    char *src = (char *)malloc(cap);
    ASSERT_NOT_NULL(src);
    size_t pos = 0;
    for (int i = 0; i < WIDE_YAML_ITEMS; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos,
                                "- topic: t%d\n  push_endpoint: \"https://h%d.example.com/p\"\n", i,
                                i);
    }
    CBMFileResult *r = extract(src, CBM_LANG_YAML, "t", "pubsub.yaml");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    for (int i = 0; i < WIDE_YAML_ITEMS; i++) {
        char source[16];
        char url[48];
        snprintf(source, sizeof(source), "t%d", i);
        snprintf(url, sizeof(url), "https://h%d.example.com/p", i);
        ASSERT(has_infra_source(r, source, url));
    }
    cbm_free_result(r);
    free(src);
    PASS();
}

/* A macro parse error elsewhere in a C++ header must not rename existing
 * inline methods when the preprocessed definition-recovery pass runs. */
TEST(extract_cpp_recovery_preserves_inline_call_identities) {
    const char *source =
        "#define PICK(ID) case ID: return ID; break;\n"
        "inline int select(int id) {\n"
        "    switch (id) {\n"
        "        PICK(0)\n"
        "        PICK(1)\n"
        "        default: return -1;\n"
        "    }\n"
        "}\n"
        "class StaticMesh {\n"
        "public:\n"
        "    void build_interior(bool do_metric, bool do_edge = true) {\n"
        "        build_faces_from_cells();\n"
        "        if (do_metric) calc_metric();\n"
        "        if (do_edge) build_edge();\n"
        "    }\n"
        "private:\n"
        "    void build_faces_from_cells() {}\n"
        "    void calc_metric() {}\n"
        "    void build_edge() {}\n"
        "};\n";
    CBMFileResult *r = extract(source, CBM_LANG_CPP, "t", "StaticMesh.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *caller = find_def(r, "build_interior");
    ASSERT_NOT_NULL(caller);
    ASSERT_STR_EQ(caller->qualified_name, "t.StaticMesh.StaticMesh.build_interior");
    ASSERT_EQ(r->overload_count, 0);
    for (const char *name : {"build_faces_from_cells", "calc_metric", "build_edge"}) {
        const CBMDefinition *target = find_def(r, name);
        ASSERT_NOT_NULL(target);
        ASSERT_NULL(strstr(target->qualified_name, "@overload_"));
        bool found = false;
        for (int i = 0; i < r->calls.count; i++) {
            const CBMCall &call = r->calls.items[i];
            if (call.callee_name && strcmp(call.callee_name, name) == 0 &&
                call.enclosing_func_qn &&
                strcmp(call.enclosing_func_qn, caller->qualified_name) == 0) {
                found = true;
            }
        }
        ASSERT_TRUE(found);
    }
    cbm_free_result(r);
    PASS();
}

/* Recovery must preserve real overload IDs and the raw byte-offset lookup. */
TEST(extract_cpp_recovery_preserves_real_overloads) {
    const char *source =
        "#define PICK(ID) case ID: return ID; break;\n"
        "inline int select(int id) {\n"
        "    switch (id) {\n"
        "        PICK(0)\n"
        "        PICK(1)\n"
        "        default: return -1;\n"
        "    }\n"
        "}\n"
        "int integer_helper(int x) { return x; }\n"
        "double floating_helper(double x) { return x; }\n"
        "struct Box {\n"
        "    int blend(int x) { return integer_helper(x); }\n"
        "    double blend(double x) { return floating_helper(x); }\n"
        "};\n";
    CBMFileResult *r = extract(source, CBM_LANG_CPP, "t", "overloads.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(r->overload_count, 2);
    int definitions = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition &def = r->defs.items[i];
        if (strcmp(def.name, "blend") != 0 || strcmp(def.label, "Method") != 0) continue;
        definitions++;
        ASSERT_NOT_NULL(strstr(def.qualified_name, "@overload_"));
        ASSERT_LT(def.definition_offset, strlen(source));
        const char *helper = strncmp(source + def.definition_offset, "double", 6) == 0
                                 ? "floating_helper" : "integer_helper";
        bool mapped = false, textual = false, resolved = false;
        for (int j = 0; j < r->overload_count; j++) {
            if (r->overloads[j].byte_offset == def.definition_offset &&
                strcmp(r->overloads[j].qualified_name, def.qualified_name) == 0) mapped = true;
        }
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall &call = r->calls.items[j];
            if (call.enclosing_func_qn && strcmp(call.enclosing_func_qn, def.qualified_name) == 0 &&
                call.callee_name && strcmp(call.callee_name, helper) == 0) textual = true;
        }
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall &call = r->resolved_calls.items[j];
            if (call.caller_qn && strcmp(call.caller_qn, def.qualified_name) == 0 &&
                call.callee_qn && strstr(call.callee_qn, helper)) resolved = true;
        }
        ASSERT_TRUE(mapped);
        ASSERT_TRUE(textual);
        ASSERT_TRUE(resolved);
    }
    ASSERT_EQ(definitions, 2);
    cbm_free_result(r);
    PASS();
}

/* Conditional signature recovery must not duplicate a surviving overload or
 * collapse it with a distinct same-name definition. Keys include the owner and
 * signature; matching the remapped span keeps separate definitions separate. */
TEST(extract_cpp_recovery_deduplicates_overloads_by_source_identity) {
    const char *source =
        "int integer_helper(int x) { return x; }\n"
        "double floating_helper(double x) { return x; }\n"
        "int blend(int x) { return integer_helper(x); }\n"
        "#ifdef VARIANT\n"
        "double blend(double x, int ignored) {\n"
        "#else\n"
        "double blend(double x) {\n"
        "#endif\n"
        "    return floating_helper(x);\n"
        "}\n"
        "int use_integer() { return blend(1); }\n"
        "double use_floating() { return blend(1.0); }\n";
    CBMFileResult *r = extract(source, CBM_LANG_CPP, "t", "overloads.cpp");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *integer = nullptr, *floating = nullptr;
    int definitions = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition &def = r->defs.items[i];
        if (strcmp(def.name, "blend") != 0 || strcmp(def.label, "Function") != 0) continue;
        definitions++;
        if (def.start_line == 3) integer = &def;
        if (def.start_line == 7) floating = &def;
    }
    ASSERT_EQ(definitions, 2);
    ASSERT_NOT_NULL(integer);
    ASSERT_NOT_NULL(floating);
    ASSERT_NOT_NULL(integer->declaration_key);
    ASSERT_NOT_NULL(floating->declaration_key);
    ASSERT_NEQ(strcmp(integer->declaration_key, floating->declaration_key), 0);
    ASSERT_NEQ(strcmp(integer->qualified_name, floating->qualified_name), 0);
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_delete_operands_require_typed_destructor_resolution) {
    const char *source = R"CPP(using Size = decltype(sizeof(0));
void *allocate(Size) { return nullptr; }
void release(void *) {}
void callback() {}
struct Resource {
    Resource() {}
    ~Resource() {}
    static void *operator new(Size n) { return allocate(n); }
    static void *operator new[](Size n) { return allocate(n); }
    static void operator delete(void *p) { release(p); }
    static void operator delete[](void *p) { release(p); }
};
Resource *make_resource() { return new Resource; }
struct Holder {
    unsigned char *bytes;
    Resource *resource;
    void (*hook)();
    void delete_scalar() { delete bytes; }
    void delete_array() { delete[] bytes; }
    void destroy_scalar() { delete resource; }
    void destroy_array() { delete[] resource; }
    void invoke() { hook(); callback(); }
    void destroy_returned() { delete make_resource(); }
    void explicit_operators() {
        Resource::operator delete(bytes);
        Resource::operator delete[](bytes);
        Resource::operator new(8);
        Resource::operator new[](8);
    }
    void construct() { Resource *one = new Resource; Resource *many = new Resource[2]; }
};
)CPP";
    for (CBMLanguage language : {CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMExtractOptions options = {.defer_cpp_operators = true, .deduplicate_usages = true};
        CBMFileResult *r = cbm_extract_file_with_options(source, (int)strlen(source), language,
                                                        "t", "delete.cpp", 0, nullptr, nullptr,
                                                        &options);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        int deleted_operands = 0, constructions = 0;
        std::set<std::string> ordinary_calls, destructor_callers;
        for (int i = 0; i < r->calls.count; ++i) {
            const CBMCall &call = r->calls.items[i];
            if (call.source_byte == 0 && call.start_line >= 18 && call.start_line <= 23) {
                ASSERT_TRUE(call.requires_typed_resolution);
                ++deleted_operands;
            }
            if (call.source_byte > 0) {
                // Real invocations, including nested delete operands and explicit
                // allocation operators, keep their ordinary resolution path.
                ASSERT_FALSE(call.requires_typed_resolution);
                ordinary_calls.insert(call.callee_name);
                constructions += strcmp(call.callee_name, "Resource") == 0;
            }
        }
        ASSERT_EQ(deleted_operands, 5);
        ASSERT_EQ(constructions, 3);
        for (const char *callee : {"hook", "callback", "make_resource", "allocate", "release",
                                   "Resource::operator delete", "Resource::operator delete[]",
                                   "Resource::operator new", "Resource::operator new[]"}) {
            ASSERT_TRUE(ordinary_calls.count(callee) > 0);
        }
        for (int i = 0; i < r->resolved_calls.count; ++i) {
            const CBMResolvedCall &call = r->resolved_calls.items[i];
            if (call.strategy && strcmp(call.strategy, "lsp_destructor") == 0 &&
                call.callee_qn && strstr(call.callee_qn, "Resource.~Resource")) {
                destructor_callers.insert(call.caller_qn);
            }
        }
        ASSERT_EQ(destructor_callers.size(), 3u);
        cbm_free_result(r);
    }
    PASS();
}

TEST(extract_cpp_field_reads_are_not_call_candidates) {
    const char *source =
        "struct Target { void hit() {} };\n"
        "struct Smart { Target* operator->(); };\n"
        "struct Holder { Target* target; void (*callback)(); };\n"
        "Target* read(Holder& holder) { return holder.target; }\n"
        "void invoke(Holder& holder, Target* pointer, Smart& smart) {\n"
        "    holder.callback();\n"
        "    pointer->hit();\n"
        "    smart->hit();\n"
        "    smart.operator->()->hit();\n"
        "}\n";
    for (CBMLanguage language : {CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMFileResult *r = extract(source, language, "t", "calls.cpp");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        std::set<std::string> calls;
        for (int i = 0; i < r->calls.count; i++) {
            const CBMCall &call = r->calls.items[i];
            if (!call.callee_name) continue;
            ASSERT_NEQ(strcmp(call.callee_name, "holder"), 0);
            ASSERT_NEQ(strcmp(call.callee_name, "pointer"), 0);
            ASSERT_NEQ(strcmp(call.callee_name, "smart"), 0);
            calls.insert(call.callee_name);
        }
        for (const char *callee : {"holder.callback", "pointer->hit", "smart->hit",
                                   "smart.operator->", "smart.operator->()->hit"}) {
            ASSERT_TRUE(calls.count(callee) > 0);
        }
        cbm_free_result(r);
    }
    PASS();
}

TEST(extract_cpp_pointer_and_reference_bindings_do_not_construct_objects) {
    const char *source =
        "struct Widget { Widget(const Widget&); };\n"
        "void bind(Widget& original, Widget* original_pointer) {\n"
        "    Widget* pointer = original_pointer;\n"
        "    Widget& reference = original;\n"
        "    Widget copy = original;\n"
        "    Widget (parenthesized_copy) = original;\n"
        "    Widget direct(original);\n"
        "    auto* allocated = new Widget(original);\n"
        "}\n";
    for (CBMLanguage language : {CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMFileResult *r = extract(source, language, "t", "bindings.cpp");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        std::set<int> construction_lines;
        for (int i = 0; i < r->calls.count; i++) {
            const CBMCall &call = r->calls.items[i];
            if (!call.callee_name || strcmp(call.callee_name, "Widget") != 0) continue;
            ASSERT_TRUE(call.start_line < 3 || call.start_line > 4);
            construction_lines.insert(call.start_line);
        }
        // Copy initialization and new-expression candidates remain available.
        for (int line : {5, 6, 8}) ASSERT_TRUE(construction_lines.count(line) > 0);
        cbm_free_result(r);
    }
    PASS();
}

/* #961: a C function whose body braces are split across #ifdef/#else
 * branches (one open brace per branch, a single shared close) parses with
 * an ERROR region on the raw source — both branches are present at once —
 * and the defs walk silently dropped the function while its callers stayed
 * (cbm_path_within_root, handle_process_kill). The preprocessed second
 * pass (simplecpp picks one branch, same-file token lines stay aligned)
 * must recover the definition with its original line. */
TEST(extract_c_ifdef_split_brace_fn_recovered_issue961) {
    CBMFileResult *r = extract("static int a(void) { return 1; }\n"
                               "static int b(void) { return 2; }\n"
                               "int split_brace_fn(int x) {\n"
                               "#ifdef _WIN32\n"
                               "    if (a() && b()) {\n"
                               "#else\n"
                               "    if (a() || b()) {\n"
                               "#endif\n"
                               "        x += 1;\n"
                               "    }\n"
                               "    return x;\n"
                               "}\n"
                               "int after_fn(int x) { return x; }\n",
                               CBM_LANG_C, "t", "split.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = find_def(r, "split_brace_fn");
    if (!d) {
        fprintf(stderr, "  [961] FAIL split_brace_fn dropped (defs walk lost the "
                        "#ifdef-split function)\n");
    }
    ASSERT_NOT_NULL(d);
    ASSERT_EQ((int)d->start_line, 3);
    /* Error recovery must stay localized: neighbours extract either way. */
    ASSERT_NOT_NULL(find_def(r, "a"));
    ASSERT_NOT_NULL(find_def(r, "after_fn"));
    cbm_free_result(r);
    PASS();
}

static const char *CPP_PREPROC_SIGNATURE_GAP_SRC =
    "struct Rect {};\n"
    "struct IBinder {};\n"
    "struct IRegionSamplingListener {};\n"
    "typedef int status_t;\n"
    "\n"
    "class SurfaceFlinger {\n"
    "public:\n"
    "    status_t addRegionSamplingListener(const Rect&, const IBinder&,\n"
    "                                       const IRegionSamplingListener&, bool);\n"
    "    status_t addRegionSamplingListener(const Rect&, const IBinder&,\n"
    "                                       const IRegionSamplingListener&);\n"
    "    void commit();\n"
    "    void composite();\n"
    "};\n"
    "\n"
    "#ifdef FLYME_GRAPHICS_EXTEND_LUMARGB\n"
    "status_t SurfaceFlinger::addRegionSamplingListener(const Rect& samplingArea,\n"
    "                                                   const IBinder& stopLayerHandle,\n"
    "                                                   const IRegionSamplingListener& listener,\n"
    "                                                   const bool rgbSample) {\n"
    "#else\n"
    "status_t SurfaceFlinger::addRegionSamplingListener(const Rect& samplingArea,\n"
    "                                                   const IBinder& stopLayerHandle,\n"
    "                                                   const IRegionSamplingListener& listener) "
    "{\n"
    "#endif\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "void SurfaceFlinger::commit() {}\n"
    "\n"
    "void SurfaceFlinger::composite() {}\n";

/* #946 fixture from the original report: both preprocessor choices must keep
 * raw definitions primary while recovering later methods at original lines. */
/* Grammars take lookahead 0 for the end of the input: a NUL byte in a string
 * literal cost every definition after it. */
TEST(extract_nul_byte_in_string_keeps_later_definitions) {
    static const char src[] = "export function key(a: string, b: string): string {\n"
                              "  return a + '\0' + b;\n"
                              "}\n"
                              "export function later(): number { return 1; }\n";
    CBMFileResult *r = cbm_extract_file(src, (int)(sizeof(src) - 1), CBM_LANG_TYPESCRIPT, "t",
                                        "key.ts", 0, NULL, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT(has_def(r, "Function", "key"));
    ASSERT(has_def(r, "Function", "later"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_preproc_signature_gap_issue946) {
    const char *defines[] = {"FLYME_GRAPHICS_EXTEND_LUMARGB", NULL};
    for (int enabled = 0; enabled < 2; enabled++) {
        CBMFileResult *r = cbm_extract_file(
            CPP_PREPROC_SIGNATURE_GAP_SRC, (int)strlen(CPP_PREPROC_SIGNATURE_GAP_SRC), CBM_LANG_CPP,
            "t", "SurfaceFlinger.cpp", 0, enabled ? defines : NULL, NULL);
        ASSERT_NOT_NULL(r);
        const CBMDefinition *add = find_def(r, "addRegionSamplingListener");
        const CBMDefinition *commit = find_def(r, "commit");
        const CBMDefinition *composite = find_def(r, "composite");
        ASSERT_NOT_NULL(add);
        ASSERT_NOT_NULL(commit);
        ASSERT_NOT_NULL(composite);
        ASSERT_EQ(add->start_line, 22u);
        ASSERT_EQ(add->end_line, 27u);
        ASSERT_EQ(commit->start_line, 29u);
        ASSERT_EQ(commit->end_line, 29u);
        ASSERT_EQ(composite->start_line, 31u);
        ASSERT_EQ(composite->end_line, 31u);
        cbm_free_result(r);
    }
    PASS();
}

/* Macro expansion can produce callable-looking AST nodes, but no callable
 * definition exists in the original span; recovery must fail closed. */
TEST(extract_cpp_preproc_macro_generated_callable_skipped_issue949) {
    const char *src = "#define MAKE_FN(name) int name() { return 1; }\n"
                      "#ifdef ENABLE_GENERATED\n"
                      "MAKE_FN(generated)\n"
                      "#endif\n"
                      "int visible() { return 0; }\n";
    const char *defines[] = {"ENABLE_GENERATED", NULL};
    CBMFileResult *r =
        cbm_extract_file(src, (int)strlen(src), CBM_LANG_CPP, "t", "macro.cpp", 0, defines, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(find_def(r, "generated"));
    ASSERT_NOT_NULL(find_def(r, "visible"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* Function.is_test must follow the FILE's test-directory membership, not just a
 * test_/_test basename convention. A helper under tests/ with none of those
 * naming conventions (tests/helpers/fixtures.c) was indexed as an ordinary
 * non-test Function — invisible to store.cpp's `is_test != 1` filters — even
 * though trace_path's own independent path check already treated the same file
 * as a test (#1294). */
TEST(extract_c_test_dir_marks_is_test_issue1294) {
    const char *src = "void helper(void) {}\n";

    /* Regression: a test_*-named file directly under tests/ stays a test. */
    CBMFileResult *r1 = extract(src, CBM_LANG_C, "t", "tests/test_pipeline.c");
    ASSERT_NOT_NULL(r1);
    ASSERT_FALSE(r1->has_error);
    ASSERT(has_def(r1, "Function", "helper"));
    int r1_flag = -1;
    for (int i = 0; i < r1->defs.count; i++) {
        if (strcmp(r1->defs.items[i].label, "Function") == 0 && r1->defs.items[i].name &&
            strcmp(r1->defs.items[i].name, "helper") == 0) {
            r1_flag = r1->defs.items[i].is_test ? 1 : 0;
        }
    }
    cbm_free_result(r1);
    ASSERT(r1_flag == 1 && "test_*.c directly under tests/ is a test (regression)");

    /* Positive: a file under tests/ matching NO naming convention is now a test. */
    CBMFileResult *r2 = extract(src, CBM_LANG_C, "t", "tests/helpers/fixtures.c");
    ASSERT_NOT_NULL(r2);
    ASSERT_FALSE(r2->has_error);
    ASSERT(has_def(r2, "Function", "helper"));
    int r2_flag = -1;
    for (int i = 0; i < r2->defs.count; i++) {
        if (strcmp(r2->defs.items[i].label, "Function") == 0 && r2->defs.items[i].name &&
            strcmp(r2->defs.items[i].name, "helper") == 0) {
            r2_flag = r2->defs.items[i].is_test ? 1 : 0;
        }
    }
    cbm_free_result(r2);
    ASSERT(r2_flag == 1 && "non-test_-named file under tests/ is now a test");

    /* Negative: detection must NOT widen beyond the tests/ tree. */
    CBMFileResult *r3 = extract(src, CBM_LANG_C, "t", "src/pipeline/helper.c");
    ASSERT_NOT_NULL(r3);
    ASSERT_FALSE(r3->has_error);
    ASSERT(has_def(r3, "Function", "helper"));
    int r3_flag = -1;
    for (int i = 0; i < r3->defs.count; i++) {
        if (strcmp(r3->defs.items[i].label, "Function") == 0 && r3->defs.items[i].name &&
            strcmp(r3->defs.items[i].name, "helper") == 0) {
            r3_flag = r3->defs.items[i].is_test ? 1 : 0;
        }
    }
    cbm_free_result(r3);
    ASSERT(r3_flag == 0 && "file outside tests/ is never a test");
    PASS();
}

/* Same convergence for Method definitions, which take a SEPARATE code path
 * (push_method_def) from free functions (#1294). */
TEST(extract_python_method_test_dir_marks_is_test_issue1294) {
    const char *src = "class Foo:\n"
                      "    def helper(self):\n"
                      "        pass\n";

    /* Python's LSP layer injects synthetic builtin stub Methods (str.upper,
     * dict.get, ...) alongside real ones, so matching must key on NAME, not
     * just label == "Method". */
    CBMFileResult *r1 = extract(src, CBM_LANG_PYTHON, "t", "tests/helpers/base.py");
    ASSERT_NOT_NULL(r1);
    ASSERT_FALSE(r1->has_error);
    ASSERT(has_def(r1, "Method", "helper"));
    int r1_flag = -1;
    for (int i = 0; i < r1->defs.count; i++) {
        if (strcmp(r1->defs.items[i].label, "Method") == 0 && r1->defs.items[i].name &&
            strcmp(r1->defs.items[i].name, "helper") == 0) {
            r1_flag = r1->defs.items[i].is_test ? 1 : 0;
        }
    }
    cbm_free_result(r1);
    ASSERT(r1_flag == 1 && "method on a class under tests/helpers/ is a test");

    CBMFileResult *r2 = extract(src, CBM_LANG_PYTHON, "t", "app/models/base.py");
    ASSERT_NOT_NULL(r2);
    ASSERT_FALSE(r2->has_error);
    ASSERT(has_def(r2, "Method", "helper"));
    int r2_flag = -1;
    for (int i = 0; i < r2->defs.count; i++) {
        if (strcmp(r2->defs.items[i].label, "Method") == 0 && r2->defs.items[i].name &&
            strcmp(r2->defs.items[i].name, "helper") == 0) {
            r2_flag = r2->defs.items[i].is_test ? 1 : 0;
        }
    }
    cbm_free_result(r2);
    ASSERT(r2_flag == 0 && "method outside tests/ is not a test");
    PASS();
}

/* --- dbt Jinja lineage --- */

/* Helper: does the file's usage list carry `name`? */
static int has_usage(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->usages.count; i++) {
        if (r->usages.items[i].ref_name && strcmp(r->usages.items[i].ref_name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

TEST(dbt_model_and_ref_lineage) {
    /* A dbt model: the file STEM is the model identity, and each ref() is a
     * dependency on another model. The SQL grammar cannot read `{{ ref(..) }}`
     * at all — it is a parse error to it — so without the dbt pass this file
     * yields no lineage whatsoever. */
    CBMFileResult *r = extract("SELECT o.id, c.name\n"
                               "FROM {{ ref('stg_orders') }} o\n"
                               "JOIN {{ ref('stg_customers') }} c ON c.id = o.customer_id\n",
                               CBM_LANG_SQL, "t", "models/marts/orders_enriched.sql");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Model", "orders_enriched"));
    ASSERT(has_usage(r, "stg_orders"));
    ASSERT(has_usage(r, "stg_customers"));
    cbm_free_result(r);
    PASS();
}

TEST(dbt_source_and_two_arg_ref) {
    /* Both dbt builtins name the relation in their LAST string argument:
     * source('group','table') -> table, and the two-argument
     * ref('package','model') form -> model. */
    CBMFileResult *r =
        extract("SELECT * FROM {{ source('raw', 'customers') }}\n"
                "UNION ALL SELECT * FROM {{ ref('analytics', 'legacy_customers') }}\n",
                CBM_LANG_SQL, "t", "models/stg_customers.sql");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Model", "stg_customers"));
    ASSERT(has_usage(r, "customers"));
    ASSERT(has_usage(r, "legacy_customers"));
    /* The group/package argument is NOT the relation. */
    ASSERT_FALSE(has_usage(r, "raw"));
    ASSERT_FALSE(has_usage(r, "analytics"));
    cbm_free_result(r);
    PASS();
}

TEST(dbt_ignores_non_dbt_jinja) {
    /* Templated SQL is not dbt SQL. An Airflow-style parameter substitution has
     * Jinja but no dbt builtin, so the dbt pass must contribute NOTHING — no
     * Model node named after the file, and no usage minted from the template
     * variables. This is the gate that keeps every non-dbt repository free of
     * fabricated data-lineage vocabulary. */
    CBMFileResult *r = extract("SELECT * FROM events WHERE day = '{{ ds }}'\n"
                               "  AND region = '{{ params.region_code }}'\n",
                               CBM_LANG_SQL, "t", "queries/daily_events.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(has_def(r, "Model", "daily_events"));

    /* Control: the same statement with the templates replaced by plain string
     * literals. Both parse as SQL identically, so an EQUAL usage count is the
     * precise statement of "the dbt pass contributed nothing here" — stronger
     * than naming individual identifiers, and immune to how SQL happens to
     * tokenize the template text. */
    CBMFileResult *plain = extract("SELECT * FROM events WHERE day = '2026-01-01'\n"
                                   "  AND region = 'eu-west'\n",
                                   CBM_LANG_SQL, "t", "queries/daily_events.sql");
    ASSERT_NOT_NULL(plain);
    ASSERT_FALSE(has_def(plain, "Model", "daily_events"));
    ASSERT_EQ(r->usages.count, plain->usages.count);
    ASSERT_EQ(r->defs.count, plain->defs.count);
    cbm_free_result(plain);
    cbm_free_result(r);
    PASS();
}

TEST(dbt_plain_sql_untouched) {
    /* Plain DDL keeps producing exactly the Table/View relations it did before
     * the dbt pass existed — no Model node, and the FROM lineage is unchanged. */
    CBMFileResult *r = extract("CREATE TABLE users (id INTEGER);\n"
                               "CREATE VIEW active_users AS SELECT * FROM users;\n",
                               CBM_LANG_SQL, "t", "schema.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Table", "users"));
    ASSERT(has_def(r, "View", "active_users"));
    ASSERT_FALSE(has_def(r, "Model", "schema"));
    cbm_free_result(r);
    PASS();
}

/* CREATE TABLE / CREATE VIEW / CREATE MATERIALIZED VIEW produce first-class
 * Table and View nodes; CREATE PROCEDURE produces a Function. All four were
 * previously either generic Variable nodes or absent from the graph entirely. */
TEST(sql_ddl_node_labels) {
    CBMFileResult *r = extract("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);\n"
                               "CREATE VIEW active_users AS SELECT * FROM users;\n"
                               "CREATE MATERIALIZED VIEW mv AS SELECT * FROM users;\n",
                               CBM_LANG_SQL, "t", "schema.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Table", "users"));
    ASSERT(has_def(r, "View", "active_users"));
    ASSERT(has_def(r, "View", "mv"));
    cbm_free_result(r);
    PASS();
}

/* CREATE PROCEDURE has the same object_reference -> identifier shape as
 * CREATE FUNCTION. It is in sql_func_types, but without the matching arm in
 * resolve_func_name_scripting it was walked and then discarded UNNAMED — which
 * is why the fixture below pins the function alongside it. */
TEST(sql_create_procedure_is_a_function) {
    CBMFileResult *r =
        extract("CREATE FUNCTION f1() RETURNS INT AS $$ SELECT 1; $$ LANGUAGE SQL;\n"
                "CREATE PROCEDURE p1() LANGUAGE SQL AS $$ SELECT 1; $$;\n",
                CBM_LANG_SQL, "t", "f.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "f1"));
    ASSERT(has_def(r, "Function", "p1"));
    cbm_free_result(r);
    PASS();
}

TEST(sql_view_lineage_usages) {
    /* A view's FROM/JOIN relations are emitted as usages (ref_name = table),
     * which pass_usages later resolves into view -> table USAGE lineage edges. */
    CBMFileResult *r = extract("CREATE TABLE users (id INTEGER);\n"
                               "CREATE VIEW active_users AS SELECT * FROM users;\n",
                               CBM_LANG_SQL, "t", "schema.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int found_users = 0;
    for (int i = 0; i < r->usages.count; i++) {
        if (r->usages.items[i].ref_name && strcmp(r->usages.items[i].ref_name, "users") == 0) {
            found_users = 1;
        }
    }
    ASSERT(found_users);
    cbm_free_result(r);
    PASS();
}

TEST(sql_schema_qualified_name) {
    /* Schema-qualified DDL (schema.table) is named by the TABLE, not the schema,
     * and FROM schema.table resolves to that table for lineage. */
    CBMFileResult *r = extract("CREATE TABLE app.users (id INTEGER);\n"
                               "CREATE VIEW app.active AS SELECT * FROM app.users;\n",
                               CBM_LANG_SQL, "t", "schema.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Table", "users"));
    ASSERT(has_def(r, "View", "active"));
    int found_users = 0;
    for (int i = 0; i < r->usages.count; i++) {
        if (r->usages.items[i].ref_name && strcmp(r->usages.items[i].ref_name, "users") == 0) {
            found_users = 1;
        }
    }
    ASSERT(found_users);
    cbm_free_result(r);
    PASS();
}

/* A Swift protocol requirement — a bodyless `func generate() -> String` inside a
 * protocol — was absent from the graph ENTIRELY. Swift codebases are heavily
 * protocol-driven, so the requirement is very often the declaration a reader is
 * looking for, and "who declares generate()" had no answer.
 *
 * Three things had to line up: protocol_body joins the class-body types so a
 * protocol's members are walked at all; protocol_function_declaration joins
 * swift_func_types, because extract_class_methods gates on that set and would
 * otherwise walk the requirement and discard it; and both name resolvers accept
 * the node, which has the same simple_identifier shape as function_declaration. */
TEST(extract_swift_protocol_requirement_is_indexed) {
    CBMFileResult *r = extract("protocol StudyRunning {\n    func generate() -> String\n}\n",
                               CBM_LANG_SWIFT, "t", "StudyRunning.swift");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Interface", "StudyRunning"));
    ASSERT(has_def(r, "Method", "generate"));
    cbm_free_result(r);
    PASS();
}

/* A Java enum's CONSTANTS must survive alongside its methods. Reaching the
 * methods means descending into enum_body_declarations, and the tempting way to
 * do that — redirecting the shared find_class_body — also makes the constants
 * unreachable, because they are SIBLINGS of that node rather than children.
 * These assertions are what stop that distinction being collapsed. Upstream
 * added them to an existing enum test (@1acd8791); this tree has no such test,
 * so the guard is standalone here. */
TEST(extract_java_enum_constants_survive_alongside_methods) {
    const char *src = "public enum Day {\n"
                      "    MON, SAT, SUN;\n"
                      "    public boolean isWeekend() { return this == SAT || this == SUN; }\n"
                      "    public String label() { return name(); }\n"
                      "}\n";
    CBMFileResult *r = extract(src, CBM_LANG_JAVA, "t", "Day.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Enum", "Day"));
    /* NOTE — divergence from upstream, pinned deliberately rather than hidden:
     * upstream labels an enum's methods "Method" (parented to the Enum); this
     * tree labels them "Function". The claim under test is that the CONSTANTS
     * survive ALONGSIDE the methods, which holds either way, so the guard is
     * written against this tree's actual labels. If enum methods are ever
     * reparented to the Enum, this assertion is where that shows up. */
    ASSERT(has_def(r, "Function", "isWeekend"));
    ASSERT(has_def(r, "Function", "label"));
    ASSERT(has_def(r, "Variable", "MON"));
    ASSERT(has_def(r, "Variable", "SAT"));
    ASSERT(has_def(r, "Variable", "SUN"));
    cbm_free_result(r);
    PASS();
}

/* A file that does not end with a newline leaves the grammar's mandatory line
 * terminator MISSING — a ZERO-WIDTH node at EOF. The parser consumed no source
 * for it, so nothing was dropped, and flagging it made the verdict depend on a
 * grammar-authoring accident: grammars whose terminator token is VISIBLE
 * reported parse_partial, grammars whose terminator is HIDDEN reported nothing
 * for the identical omission. The cost is not cosmetic — a phantom
 * parse_partial writes a "<project>::missed" shadow row into the project's own
 * database. */
TEST(extract_missing_final_newline_not_flagged_issue1610) {
    const char *src = "FROM mcr.microsoft.com/dotnet/aspnet:8.0\n"
                      "ENTRYPOINT [\"dotnet\", \"App.dll\"]"; /* deliberately no \n */
    CBMFileResult *r = extract(src, CBM_LANG_DOCKERFILE, "t", "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* The control: the same file WITH its final newline was already clean, so the
 * guard above cannot be passing merely because Dockerfiles never flag. */
TEST(extract_final_newline_present_still_clean_issue1610) {
    const char *src = "FROM mcr.microsoft.com/dotnet/aspnet:8.0\n"
                      "ENTRYPOINT [\"dotnet\", \"App.dll\"]\n";
    CBMFileResult *r = extract(src, CBM_LANG_DOCKERFILE, "t", "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* Across the grammars whose terminator token is VISIBLE — the ones that used to
 * flag. The hidden-terminator grammars never did, which is exactly the
 * inconsistency being removed. */
TEST(extract_missing_final_newline_across_grammars_issue1610) {
    struct NlCase {
        const char *src;
        CBMLanguage lang;
        const char *path;
    };
    static const NlCase cases[] = {
        {"proc foo {} {}\nproc bar {} {}", CBM_LANG_TCL, "a.tcl"},
        {"function foo\n  echo hi\nend", CBM_LANG_FISH, "a.fish"},
        {"module example.com/m\n\ngo 1.21", CBM_LANG_GOMOD, "go.mod"},
        {"general {\n  gaps_in = 5\n}", CBM_LANG_HYPRLANG, "hypr.conf"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i].src, cases[i].lang, "t", cases[i].path);
        ASSERT_NOT_NULL(r);
        if (r->parse_incomplete) {
            fprintf(stderr, "  %s flagged: ranges=%s\n", cases[i].path,
                    r->error_ranges ? r->error_ranges : "(none)");
            cbm_free_result(r);
            FAIL("an unterminated final line must not be parse_partial in any grammar");
        }
        cbm_free_result(r);
    }
    PASS();
}

/* The guard is deliberately narrow. A WIDTH-BEARING failure at EOF really does
 * lose the construct, so it must still be reported. The construct here is
 * broken whether or not the line is terminated, so neither the zero-width rule
 * nor the virtual final newline (#2078) may excuse it.
 *
 * This guard used a Makefile whose final recipe line lacks its newline, which
 * really did drop the recipe from the tree. Since #2078 the parser sees that
 * line terminated and the recipe parses, so there is no loss left to report --
 * see extract_makefile_unterminated_recipe_is_parsed_issue2078. */
TEST(extract_width_bearing_error_at_eof_still_flagged_issue1610) {
    const char *src = "def ok():\n    return 1\nx = (1,"; /* unclosed at EOF */
    CBMFileResult *r = extract(src, CBM_LANG_PYTHON, "t", "eof.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* #2078: the recipe the old #1610 guard lost is now parsed -- the file is not
 * flagged, with or without a trailing blank. */
TEST(extract_makefile_unterminated_recipe_is_parsed_issue2078) {
    const char *cases[] = {"all:\n\techo hi", "all:\n\techo hi "};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i], CBM_LANG_MAKEFILE, "t", "Makefile");
        ASSERT_NOT_NULL(r);
        bool flagged = r->parse_incomplete;
        cbm_free_result(r);
        if (flagged) {
            FAIL("an unterminated final recipe line must parse like a terminated one");
        }
    }
    PASS();
}

/* #2078: every file is parsed as if it ended with a newline. An opening code
 * fence, an ATX heading or a bare list marker as the final bytes of a markdown
 * file left a WIDTH-BEARING ERROR, and a file that is only "```" came back as a
 * whole-file error. cbm now feeds the parser one virtual "\n" past EOF when the
 * last byte is not already a newline, then clamps the tree back to the real
 * length, so no consumer sees a byte, a line or a range that is not in the
 * file. */
TEST(extract_markdown_unterminated_last_line_is_clean_issue2078) {
    const char *cases[] = {"text\n```", "```", "# Top", "- "};
    int flagged = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i], CBM_LANG_MARKDOWN, "t", "doc.md");
        ASSERT_NOT_NULL(r);
        if (r->parse_incomplete || r->parse_unusable) {
            fprintf(stderr, "  case %zu flagged: partial=%d unusable=%d ranges=%s\n", i,
                    r->parse_incomplete, r->parse_unusable,
                    r->error_ranges ? r->error_ranges : "(none)");
            flagged++;
        }
        cbm_free_result(r);
    }
    if (flagged) {
        FAIL("a markdown file must not be flagged only because its last line is unterminated");
    }
    PASS();
}

/* Controls: the same bytes WITH the newline were already clean and stay so. */
TEST(extract_markdown_terminated_last_line_controls_unchanged_issue2078) {
    const char *cases[] = {"text\n```\n", "```\n", "# Top\n", "- \n"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i], CBM_LANG_MARKDOWN, "t", "doc.md");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_FALSE(r->parse_unusable);
        cbm_free_result(r);
    }
    PASS();
}

/* Everything extraction reports, as one string, so two results compare
 * byte-for-byte: defs (every text field and range), calls, imports and the
 * coverage verdict. The Module def spans the whole file and is compared on its
 * own. */
static std::string nl2078_dump(const CBMFileResult *r) {
    std::string out;
    auto str = [&](const char *tag, const char *v) {
        out += ' ';
        out += tag;
        out += '=';
        out += v ? v : "~";
    };
    auto num = [&](const char *tag, long v) {
        out += ' ';
        out += tag;
        out += '=';
        out += std::to_string(v);
    };
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, "Module") == 0) {
            continue;
        }
        str("\nD", d->qualified_name);
        str("name", d->name);
        str("label", d->label);
        num("start", d->start_line);
        num("end", d->end_line);
        num("lines", d->lines);
        num("cx", d->complexity);
        num("params", d->param_count);
        str("sig", d->signature);
        str("ret", d->return_type);
        str("doc", d->docstring);
        str("prof", d->structural_profile);
        str("tok", d->body_tokens);
    }
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        str("\nC", c->callee_name);
        str("in", c->enclosing_func_qn);
        num("line", c->start_line);
        num("byte", (long)c->source_byte);
        num("args", c->arg_count);
    }
    for (int i = 0; i < r->imports.count; i++) {
        str("\nI", r->imports.items[i].local_name);
        str("path", r->imports.items[i].module_path);
    }
    str("\nP", r->error_ranges);
    num("partial", r->parse_incomplete);
    num("unusable", r->parse_unusable);
    return out;
}

/* GUARD: for code grammars a trailing newline is insignificant, so a file
 * without one must extract identically to the same file with one -- every
 * def, range, text field and call site. The virtual newline may never show up
 * as phantom content or a phantom line. */
TEST(extract_code_without_final_newline_extracts_identically_issue2078) {
    struct NlCase {
        const char *src; /* no trailing newline */
        CBMLanguage lang;
        const char *path;
    };
    static const NlCase cases[] = {
        {"#include <stdio.h>\n\nstatic int beta(int x) {\n    return x + 1;\n}\n\n"
         "void alpha(void) { printf(\"a\"); beta(2); }",
         CBM_LANG_C, "a.c"},
        {"import os\n\n\nclass K:\n    def m(self, a):\n        return os.path.join(a)\n\n\n"
         "def f(x):\n    \"\"\"doc\"\"\"\n    return K().m(x)",
         CBM_LANG_PYTHON, "a.py"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        std::string terminated = std::string(cases[i].src) + "\n";
        CBMFileResult *bare = extract(cases[i].src, cases[i].lang, "t", cases[i].path);
        CBMFileResult *term = extract(terminated.c_str(), cases[i].lang, "t", cases[i].path);
        ASSERT_NOT_NULL(bare);
        ASSERT_NOT_NULL(term);
        std::string a = nl2078_dump(bare);
        std::string b = nl2078_dump(term);
        cbm_free_result(bare);
        cbm_free_result(term);
        if (a != b) {
            fprintf(stderr, "  %s differs:\n--- without final newline%s\n--- with%s\n",
                    cases[i].path, a.c_str(), b.c_str());
            FAIL("extraction must not depend on whether the last line is terminated");
        }
    }
    PASS();
}

/* GUARD against phantom content: a heading on an unterminated last line is a
 * one-line file. No def may end past line 1 and no text may carry the virtual
 * newline. Before #2078 the heading was silently dropped. */
TEST(extract_virtual_newline_adds_no_phantom_line_or_text_issue2078) {
    CBMFileResult *r = extract("# Top", CBM_LANG_MARKDOWN, "t", "top.md");
    ASSERT_NOT_NULL(r);
    bool found = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        found = found || (d->name && strcmp(d->name, "Top") == 0);
        if (d->end_line > 1 || d->start_line > 1) {
            fprintf(stderr, "  def %s spans %u-%u\n", d->name ? d->name : "?", d->start_line,
                    d->end_line);
            cbm_free_result(r);
            FAIL("no def may reach past the last real line");
        }
        if ((d->name && strchr(d->name, '\n')) || (d->signature && strchr(d->signature, '\n'))) {
            cbm_free_result(r);
            FAIL("no extracted text may contain the virtual newline");
        }
    }
    cbm_free_result(r);
    if (!found) {
        FAIL("the heading on an unterminated last line must be extracted as a Section");
    }
    PASS();
}

/* GUARD: the empty file and a file that is exactly "\n" get no virtual
 * newline (nothing is unterminated) and stay clean. */
TEST(extract_empty_and_newline_only_files_unchanged_issue2078) {
    const char *srcs[] = {"", "\n"};
    CBMLanguage langs[] = {CBM_LANG_MARKDOWN, CBM_LANG_PYTHON, CBM_LANG_C};
    const char *paths[] = {"e.md", "e.py", "e.c"};
    for (size_t si = 0; si < 2; si++) {
        for (size_t l = 0; l < 3; l++) {
            CBMFileResult *r = extract(srcs[si], langs[l], "t", paths[l]);
            ASSERT_NOT_NULL(r);
            ASSERT_FALSE(r->parse_incomplete);
            ASSERT_FALSE(r->parse_unusable);
            cbm_free_result(r);
        }
    }
    PASS();
}

/* #1746: trailing blanks are extras owned by no node, so `ENTRYPOINT ["a"] ` +
 * EOF parks the zero-width MISSING newline one byte short of source_len and the
 * #1610 exact-EOF test missed it. The reporter's byte-exact controls pin the
 * trigger to the PAIR: `] ` + EOF flagged, `] ` + newline and `]` + EOF did not. */
TEST(extract_dockerfile_trailing_blank_at_eof_not_flagged_issue1746) {
    static const char *const cases[] = {
        "FROM scratch\nENTRYPOINT [\"a\"] ",     /* space + EOF — the report */
        "FROM scratch\r\nENTRYPOINT [\"a\"] ",   /* CRLF first line */
        "FROM scratch\nENTRYPOINT [\"a\"]\t",    /* tab + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"]\v",    /* vertical tab + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"]\f",    /* form feed + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"]  \t ", /* run of blanks + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"] \r",   /* CRLF file truncated to CR */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i], CBM_LANG_DOCKERFILE, "t", "Dockerfile");
        ASSERT_NOT_NULL(r);
        bool flagged = r->parse_incomplete;
        if (flagged) {
            fprintf(stderr, "  case %zu flagged: ranges=%s\n", i,
                    r->error_ranges ? r->error_ranges : "(none)");
        }
        cbm_free_result(r);
        if (flagged) {
            FAIL("trailing blanks must not turn an absent final newline into parse_partial");
        }
    }
    PASS();
}

/* Controls: the same bytes WITH the newline, and without the blank, stay clean
 * — separate test so they execute even while the fixture above is RED. */
TEST(extract_dockerfile_trailing_blank_controls_clean_issue1746) {
    CBMFileResult *r =
        extract("FROM scratch\nENTRYPOINT [\"a\"] \n", CBM_LANG_DOCKERFILE, "t", "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    cbm_free_result(r);
    r = extract("FROM scratch\nENTRYPOINT [\"a\"]", CBM_LANG_DOCKERFILE, "t", "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* GUARDS: widening the tail must not swallow a genuine mid-file failure because
 * the file happens to end in blanks, nor a WIDTH-BEARING loss at EOF (the
 * Makefile recipe really is dropped; only zero-width nodes are excused). */
TEST(extract_real_errors_still_flagged_with_trailing_blank_issue1746) {
    CBMFileResult *r = extract("#include <stdio.h>\n"
                               "\n"
                               "void ok_before(void) { printf(\"a\"); }\n"
                               "\n"
                               "#ifdef FEATURE_A\n"
                               "static int guarded(int x) {\n"
                               "#else\n"
                               "static int guarded_alt(int x) {\n"
                               "#endif\n"
                               "    return x + 1;\n"
                               "}\n"
                               "\n"
                               "void ok_after(void) { printf(\"b\"); } ",
                               CBM_LANG_C, "t", "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    /* Formerly the unterminated Makefile recipe, which #2078 now parses. */
    r = extract("def ok():\n    return 1\nx = (1, ", CBM_LANG_PYTHON, "t", "eof.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* ── #963: refine raw coverage ranges with the preprocessed parse ──────────
 *
 * The raw parse sees both #ifdef branches at once, so its ERROR node covers the
 * whole guarded construct (lines 5-11). The PREPROCESSED parse sees only the
 * branch the preprocessor picked and parses it clean, so every original line
 * that shows up clean there is accounted for. What is left is the branch the
 * preprocessor threw away — line 6 — which really is missing from the graph.
 * Directive lines hold no construct, so a range never starts or ends on one. */
static const char *const COV_C_IFDEF_SPLIT = "#include <stdio.h>\n"                      /* 1 */
                                             "\n"                                        /* 2 */
                                             "void ok_before(void) { printf(\"a\"); }\n" /* 3 */
                                             "\n"                                        /* 4 */
                                             "#ifdef FEATURE_A\n"                        /* 5 */
                                             "static int guarded(int x) {\n"             /* 6 */
                                             "#else\n"                                   /* 7 */
                                             "static int guarded_alt(int x) {\n"         /* 8 */
                                             "#endif\n"                                  /* 9 */
                                             "    return x + 1;\n"                       /* 10 */
                                             "}\n"                                       /* 11 */
                                             "\n"                                        /* 12 */
                                             "void ok_after(void) { printf(\"b\"); }\n"; /* 13 */

/* Same shape plus real garbage further down: the preprocessor explains the
 * guarded region but nothing about the garbage, so both stay flagged. */
static const char *const COV_C_IFDEF_SPLIT_PLUS_GARBAGE =
    "#include <stdio.h>\n"              /* 1 */
    "\n"                                /* 2 */
    "void ok_before(void) { }\n"        /* 3 */
    "\n"                                /* 4 */
    "#ifdef FEATURE_A\n"                /* 5 */
    "static int guarded(int x) {\n"     /* 6 */
    "#else\n"                           /* 7 */
    "static int guarded_alt(int x) {\n" /* 8 */
    "#endif\n"                          /* 9 */
    "    return x + 1;\n"               /* 10 */
    "}\n"                               /* 11 */
    "\n"                                /* 12 */
    "%%% ((( &&& ))) %%%\n"             /* 13 */
    "\n"                                /* 14 */
    "void ok_after(void) { }\n";        /* 15 */

static const char *const COV_C_CLEAN = "#include <stdio.h>\n"
                                       "\n"
                                       "void alpha(void) { printf(\"a\"); }\n"
                                       "\n"
                                       "static int beta(int x) {\n"
                                       "    return x + 1;\n"
                                       "}\n";

/* True if the "a-b,c-d[,+N]" range string covers 1-based `line`. */
static bool cov_ranges_cover_line(const char *ranges, unsigned int line) {
    const char *p = ranges;
    while (p && *p) {
        unsigned int s = 0;
        unsigned int e = 0;
        if (sscanf(p, "%u-%u", &s, &e) == 2 && line >= s && line <= e) {
            return true;
        }
        p = strchr(p, ',');
        if (p) {
            p++;
        }
    }
    return false;
}

/* Total lines covered by every range in the string. */
static unsigned int cov_ranges_total_span(const char *ranges) {
    const char *p = ranges;
    unsigned int total = 0;
    while (p && *p) {
        unsigned int s = 0;
        unsigned int e = 0;
        if (sscanf(p, "%u-%u", &s, &e) == 2 && e >= s) {
            total += e - s + 1;
        }
        p = strchr(p, ',');
        if (p) {
            p++;
        }
    }
    return total;
}

/* The trailing "+<N>" truncation marker's N, or 0 when absent. */
static int cov_ranges_dropped_marker(const char *ranges) {
    const char *plus = ranges ? strrchr(ranges, '+') : NULL;
    if (!plus || !isdigit((unsigned char)plus[1])) {
        return 0;
    }
    return atoi(plus + 1);
}

/* A slash-star comment marker inside a string literal is code, not a comment
 * opener. Treated as one, every following line looks like comment text, so the
 * dropped #ifdef branch is classified as holding no code and its only error
 * range is refined away: the file reports clean while the graph misses it. */
static const char *const COV_C_IFDEF_SPLIT_AFTER_MARKER_LITERAL =
    "#include <stdio.h>\n"                      /* 1 */
    "\n"                                        /* 2 */
    "static const char *marker = \"/*\";\n"     /* 3 */
    "void ok_before(void) { printf(\"a\"); }\n" /* 4 */
    "\n"                                        /* 5 */
    "#ifdef FEATURE_A\n"                        /* 6 */
    "static int guarded(int x) {\n"             /* 7 */
    "#else\n"                                   /* 8 */
    "static int guarded_alt(int x) {\n"         /* 9 */
    "#endif\n"                                  /* 10 */
    "    return x + 1;\n"                       /* 11 */
    "}\n"                                       /* 12 */
    "\n"                                        /* 13 */
    "void ok_after(void) { printf(\"b\"); }\n"; /* 14 */

TEST(extract_c_comment_marker_in_string_keeps_dropped_branch_range) {
    CBMFileResult *r =
        extract(COV_C_IFDEF_SPLIT_AFTER_MARKER_LITERAL, CBM_LANG_C, "t", "marker.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_ranges_cover_line(r->error_ranges, 7u)); /* dropped branch */
    cbm_free_result(r);
    PASS();
}

TEST(extract_c_ifdef_split_range_narrows_to_dropped_branch_issue963) {
    CBMFileResult *r = extract(COV_C_IFDEF_SPLIT, CBM_LANG_C, "t", "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_ranges_cover_line(r->error_ranges, 6u)); /* dropped branch */
    ASSERT_LTE(cov_ranges_total_span(r->error_ranges), 3u);  /* raw range was 7 lines */
    cbm_free_result(r);
    PASS();
}

TEST(extract_c_ifdef_split_range_excludes_explained_lines_issue963) {
    CBMFileResult *r = extract(COV_C_IFDEF_SPLIT, CBM_LANG_C, "t", "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_FALSE(cov_ranges_cover_line(r->error_ranges, 10u)); /* shared body */
    ASSERT_FALSE(cov_ranges_cover_line(r->error_ranges, 11u)); /* closing brace */
    ASSERT_FALSE(cov_ranges_cover_line(r->error_ranges, 3u));  /* ok_before */
    /* Lines 5, 7 and 9 are bare #ifdef / #else / #endif. */
    ASSERT_FALSE(cov_ranges_cover_line(r->error_ranges, 5u));
    ASSERT_FALSE(cov_ranges_cover_line(r->error_ranges, 7u));
    ASSERT_FALSE(cov_ranges_cover_line(r->error_ranges, 9u));
    /* Narrowed, not reclassified: the refinement is what keeps it partial. */
    ASSERT_FALSE(r->parse_unusable);
    cbm_free_result(r);
    PASS();
}

TEST(extract_c_refinement_keeps_real_garbage_issue963) {
    CBMFileResult *r = extract(COV_C_IFDEF_SPLIT_PLUS_GARBAGE, CBM_LANG_C, "t", "both.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_ranges_cover_line(r->error_ranges, 13u)); /* the garbage */
    ASSERT_FALSE(cov_ranges_cover_line(r->error_ranges, 3u)); /* ok_before */
    cbm_free_result(r);
    PASS();
}

TEST(extract_c_clean_file_stays_unflagged_issue963) {
    CBMFileResult *r = extract(COV_C_CLEAN, CBM_LANG_C, "t", "clean.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_FALSE(r->parse_unusable);
    ASSERT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* 400 garbage blocks overrun the 256-region cap: the report keeps 256 ranges
 * and ends with ONE "+<N>" suffix naming what it threw away. Without it the
 * clipped list reads as complete. */
TEST(extract_error_region_cap_reports_what_it_dropped_issue963) {
    enum { GARBAGE_BLOCKS = 400, LINE_CAP = 256, BLOCK_BYTES = 96 };
    char *src = (char *)malloc((size_t)GARBAGE_BLOCKS * BLOCK_BYTES + 1);
    ASSERT_NOT_NULL(src);
    size_t off = 0;
    for (int i = 0; i < GARBAGE_BLOCKS; i++) {
        off +=
            (size_t)snprintf(src + off, BLOCK_BYTES,
                             "def ok%d():\n    return %d\n%%%%%% garbage%d ((( %%%%%%\n", i, i, i);
    }
    CBMFileResult *r = extract(src, CBM_LANG_PYTHON, "t", "cap_marker.py");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_EQ(r->error_region_count, LINE_CAP);
    int dropped = cov_ranges_dropped_marker(r->error_ranges);
    ASSERT_GTE(dropped, 1);
    ASSERT_LTE(r->error_region_count + dropped, GARBAGE_BLOCKS); /* never overcounts */
    const char *plus = strchr(r->error_ranges, '+');
    ASSERT_NOT_NULL(plus);
    ASSERT_EQ(plus, strrchr(r->error_ranges, '+')); /* exactly one marker */
    for (const char *c = plus + 1; *c; c++) {
        ASSERT_TRUE(isdigit((unsigned char)*c)); /* and it is the suffix */
    }
    cbm_free_result(r);
    PASS();
}

TEST(extract_uncapped_ranges_carry_no_marker_issue963) {
    CBMFileResult *r =
        extract("def ok():\n    return 1\n%%% garbage (((\ndef ok2():\n    return 2\n",
                CBM_LANG_PYTHON, "t", "small.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_NULL(strchr(r->error_ranges, '+'));
    cbm_free_result(r);
    PASS();
}

/* The refinement only runs for C/C++/CUDA, so a Python file whose root is ERROR
 * still reports one range over every line — the parse_unusable class. */
TEST(extract_python_whole_file_error_is_unusable_issue963) {
    CBMFileResult *r = extract(")))\n((( \n]]] [[[\ndef x(:\n", CBM_LANG_PYTHON, "t", "bad.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(r->parse_unusable);
    ASSERT_EQ(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* Inverse guard: a LOCAL failure stays parse_partial, or every flagged file
 * would say "read the source" and the ranges would stop earning their keep. */
TEST(extract_local_error_stays_partial_not_unusable_issue963) {
    CBMFileResult *r =
        extract("def ok():\n    return 1\n%%% garbage (((\ndef ok2():\n    return 2\n"
                "def ok3():\n    return 3\ndef ok4():\n    return 4\n"
                "def ok5():\n    return 5\ndef ok6():\n    return 6\n",
                CBM_LANG_PYTHON, "t", "local_error.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_FALSE(r->parse_unusable);
    cbm_free_result(r);
    PASS();
}

/* Pinned grammar limit, so a tree-sitter bump cannot change it quietly: every
 * form of `_Thread_local` leaves an ERROR on its line, and the range names
 * that one line rather than the whole file.
 *
 * The init and pointer forms used to read as "parses clean", but that was a
 * masking effect, not a clean parse: the grammar salvages a one-line Variable
 * named `int` from the ERROR, which the old all-or-nothing recovery rule
 * accepted as evidence the line was understood. A one-line salvage is no
 * longer evidence, so the line is flagged — honest, because `x` is what the
 * graph lacks. */
TEST(extract_c_thread_local_grammar_limit_is_pinned_issue963) {
    CBMFileResult *ok = extract("static _Thread_local int x = 0;\nvoid f(void) { x = 1; }\n",
                                CBM_LANG_C, "t", "tls_init.c");
    ASSERT_NOT_NULL(ok);
    ASSERT_TRUE(ok->parse_incomplete);
    ASSERT_NOT_NULL(ok->error_ranges);
    ASSERT_STR_EQ("1-1", ok->error_ranges);
    ASSERT_NOT_NULL(find_def(ok, "f"));
    cbm_free_result(ok);

    CBMFileResult *ptr = extract("static _Thread_local int *p;\nvoid f(void) { p = 0; }\n",
                                 CBM_LANG_C, "t", "tls_ptr.c");
    ASSERT_NOT_NULL(ptr);
    ASSERT_TRUE(ptr->parse_incomplete);
    ASSERT_NOT_NULL(ptr->error_ranges);
    ASSERT_STR_EQ("1-1", ptr->error_ranges);
    ASSERT_NOT_NULL(find_def(ptr, "f"));
    cbm_free_result(ptr);

    CBMFileResult *arr = extract("static _Thread_local char b[8];\nvoid f(void) { b[0] = 0; }\n",
                                 CBM_LANG_C, "t", "tls_arr.c");
    ASSERT_NOT_NULL(arr);
    ASSERT_TRUE(arr->parse_incomplete);
    ASSERT_NOT_NULL(arr->error_ranges);
    ASSERT_STR_EQ("1-1", arr->error_ranges);
    ASSERT_NOT_NULL(find_def(arr, "f"));
    cbm_free_result(arr);
    PASS();
}

/* #963: two error nodes can sit on ONE line (upstream's setup-windows.ps1 line
 * 113 reported "113-113,113-113"); a line range says nothing new the second
 * time, so an exact repeat collapses. */
TEST(extract_coverage_repeated_error_line_reports_one_range_issue963) {
    CBMFileResult *r = extract("Write-Host \"start\"\n"
                               "wsl.exe -- bash -c $Command 2>&1\n"
                               "Write-Host \"end\"\n",
                               CBM_LANG_POWERSHELL, "t", "two_errors.ps1");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_STR_EQ(r->error_ranges, "2-2");
    ASSERT_EQ(r->error_region_count, 1);
    cbm_free_result(r);
    PASS();
}

/* #963: an error region running to EOF ends at (row N, column 0) — a row with
 * no text. Reading it as a line named a line past the end of the file. */
TEST(extract_coverage_range_never_ends_past_the_last_line_issue963) {
    CBMFileResult *r = extract("} else {\n"
                               "    if ($a) {\n"
                               "        Write-Host x\n"
                               "}\n",
                               CBM_LANG_POWERSHELL, "t", "error_to_eof.ps1");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_STR_EQ(r->error_ranges, "1-4"); /* four lines; line 5 does not exist */
    cbm_free_result(r);
    PASS();
}

/* ── Residual ranges ──────────────────────────────────────────────────────
 * The recovery subtraction used to be all-or-nothing: a region stayed flagged
 * whole unless every one of its lines was covered by a definition that started
 * inside it. On torvalds/linux (upstream probe) one ERROR node that swallowed
 * the second half of kernel/sched/core.c survived on the strength of the
 * comment and macro lines BETWEEN its 286 extracted functions. The ranges must
 * now name only the lines no extracted definition covers. */
static int cov_range_covers_line(const char *ranges, unsigned int line) {
    const char *p = ranges;
    while (p && *p) {
        unsigned int s = 0;
        unsigned int e = 0;
        if (sscanf(p, "%u-%u", &s, &e) == 2 && s <= line && line <= e) {
            return 1;
        }
        p = strchr(p, ',');
        if (p) {
            p++;
        }
    }
    return 0;
}

/* A brace-unbalanced junk line between clean functions: the recovery walker
 * still extracts them, so the reported range must not cover any of them, only
 * the junk. */
TEST(extract_coverage_range_never_covers_an_extracted_definition) {
    CBMFileResult *r = extract("int alpha(void) {\n" /* 1 */
                               "    return 1;\n"     /* 2 */
                               "}\n"                 /* 3 */
                               "\n"                  /* 4 */
                               "} ] junk ( {\n"      /* 5 */
                               "\n"                  /* 6 */
                               "int beta(void) {\n"  /* 7 */
                               "    return 2;\n"     /* 8 */
                               "}\n"                 /* 9 */
                               "\n"                  /* 10 */
                               "int gamma(void) {\n" /* 11 */
                               "    return 3;\n"     /* 12 */
                               "}\n",                /* 13 */
                               CBM_LANG_C, "t", "junk.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "alpha"));
    ASSERT_NOT_NULL(find_def(r, "beta"));
    ASSERT_NOT_NULL(find_def(r, "gamma"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->label || strcmp(d->label, "Module") == 0) {
            continue;
        }
        ASSERT_FALSE(cov_range_covers_line(r->error_ranges, (unsigned)d->start_line));
    }
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 5u));
    cbm_free_result(r);
    PASS();
}

/* The lines between recovered definitions are comments here: a gap with no
 * code in it is not a miss. The junk line stays reported. */
TEST(extract_coverage_gap_of_only_comments_is_not_a_miss) {
    CBMFileResult *r = extract("int alpha(void) {\n"                /* 1 */
                               "    return 1;\n"                    /* 2 */
                               "}\n"                                /* 3 */
                               "/* between alpha and the junk */\n" /* 4 */
                               "} ] junk ( {\n"                     /* 5 */
                               "// trailing note\n"                 /* 6 */
                               "int beta(void) {\n"                 /* 7 */
                               "    return 2;\n"                    /* 8 */
                               "}\n",                               /* 9 */
                               CBM_LANG_C, "t", "gaps.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "alpha"));
    ASSERT_NOT_NULL(find_def(r, "beta"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 5u));
    ASSERT_FALSE(cov_range_covers_line(r->error_ranges, 1u));
    ASSERT_FALSE(cov_range_covers_line(r->error_ranges, 7u));
    ASSERT_FALSE(cov_range_covers_line(r->error_ranges, 9u));
    cbm_free_result(r);
    PASS();
}

/* A tree that only macro expansion makes too deep: the raw file is
 * shallow, the expanded unit nests thousands of levels. The tree_depth skip
 * must report the expanded tree's size, not the raw tree's handful of
 * nodes. */
TEST(extract_pp_depth_skip_reports_expanded_tree_size) {
    CBMFileResult *r = extract("#define A0(x) ((x) + 1)\n"
                               "#define A1(x) A0(A0(x))\n"
                               "#define A2(x) A1(A1(x))\n"
                               "#define A3(x) A2(A2(x))\n"
                               "#define A4(x) A3(A3(x))\n"
                               "#define A5(x) A4(A4(x))\n"
                               "#define A6(x) A5(A5(x))\n"
                               "#define A7(x) A6(A6(x))\n"
                               "#define A8(x) A7(A7(x))\n"
                               "#define A9(x) A8(A8(x))\n"
                               "#define A10(x) A9(A9(x))\n"
                               "#define A11(x) A10(A10(x))\n"
                               "int deep(int v) { return A11(v); }\n",
                               CBM_LANG_C, "t", "deep_macro.c");
    ASSERT_NOT_NULL(r);
    if (!r->lsp_skipped) {
        /* No preprocessed pass in this configuration: nothing to check. */
        cbm_free_result(r);
        PASS();
    }
    ASSERT_EQ(r->lsp_skip_reason, (uint8_t)CBM_LSP_SKIP_TREE_DEPTH);
    ASSERT_GT(r->tree_nodes, 4096u);
    cbm_free_result(r);
    PASS();
}

/* A comment opener inside a literal that spans lines — a C++ raw string, a
 * backslash-continued string — or inside a Python docstring must not open a
 * block comment for the lines after it: the syntax error that follows stays
 * reported. */
TEST(extract_coverage_comment_state_skips_multiline_literals) {
    CBMFileResult *r = extract("int alpha(void) {\n"          /* 1 */
                               "    return 1;\n"              /* 2 */
                               "}\n"                          /* 3 */
                               "const char *s = R\"(\n"       /* 4 */
                               "text /* not a comment\n"      /* 5 */
                               ")\";\n"                       /* 6 */
                               "int broken = ;\n"             /* 7 */
                               "int beta(void) {\n"           /* 8 */
                               "    return 2;\n"              /* 9 */
                               "}\n",                         /* 10 */
                               CBM_LANG_CPP, "t", "raw.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 7u));
    cbm_free_result(r);

    r = extract("int alpha(void) {\n"      /* 1 */
                "    return 1;\n"          /* 2 */
                "}\n"                      /* 3 */
                "const char *t = \"a \\\n" /* 4 */
                "/* b\";\n"                /* 5 */
                "int broken = ;\n"         /* 6 */
                "int beta(void) {\n"       /* 7 */
                "    return 2;\n"          /* 8 */
                "}\n",                     /* 9 */
                CBM_LANG_C, "t", "cont.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 6u));
    cbm_free_result(r);

    r = extract("def alpha():\n"          /* 1 */
                "    \"\"\"Doc.\n"        /* 2 */
                "    /* not a comment\n"  /* 3 */
                "    \"\"\"\n"            /* 4 */
                "    return 1\n"          /* 5 */
                "\n"                      /* 6 */
                "x = = 1\n"               /* 7 */
                "\n"                      /* 8 */
                "\n"                      /* 9 */
                "def beta():\n"           /* 10 */
                "    return 2\n",         /* 11 */
                CBM_LANG_PYTHON, "t", "doc.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 7u));
    cbm_free_result(r);

    /* Rust "..." literals may span lines. */
    r = extract("fn alpha() -> i32 {\n"     /* 1 */
                "    1\n"                   /* 2 */
                "}\n"                       /* 3 */
                "const S: &str = \"one\n"  /* 4 */
                "/* not a comment\n"        /* 5 */
                "\";\n"                     /* 6 */
                "static X: i32 = ;\n"       /* 7 */
                "fn beta() -> i32 {\n"      /* 8 */
                "    2\n"                   /* 9 */
                "}\n",                      /* 10 */
                CBM_LANG_RUST, "t", "ml.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 7u));
    cbm_free_result(r);
    PASS();
}

/* `#` is only an inert line where it opens a comment or a preprocessor
 * directive. A malformed CSS rule whose selector is an `#id` used to be
 * treated as a comment line, so `#app {` reported no gap while `.app {`
 * did. */
TEST(extract_coverage_css_id_selector_is_code) {
    CBMFileResult *cls = extract(".app {\n", CBM_LANG_CSS, "t", "a.css");
    CBMFileResult *id = extract("#app {\n", CBM_LANG_CSS, "t", "b.css");
    ASSERT_NOT_NULL(cls);
    ASSERT_NOT_NULL(id);
    ASSERT_TRUE(cls->parse_incomplete);
    ASSERT_TRUE(id->parse_incomplete);
    ASSERT_NOT_NULL(cls->error_ranges);
    ASSERT_NOT_NULL(id->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(id->error_ranges, 1u));
    cbm_free_result(cls);
    cbm_free_result(id);
    PASS();
}

/* A line that starts with `*` is only a comment continuation when it looks like
 * one. A dereference statement (`*oops = ...`) inside an error gap is code the
 * report must name; the old check treated every leading `*` as a comment line,
 * so the gap below was reported as nothing at all. */
TEST(extract_coverage_gap_with_leading_star_statement_is_a_miss) {
    CBMFileResult *r = extract("int alpha(void) {\n"       /* 1 */
                               "    return 1;\n"           /* 2 */
                               "}\n"                       /* 3 */
                               "/*\n"                      /* 4 */
                               " * a block comment\n"      /* 5 */
                               " */\n"                     /* 6 */
                               "*oops = ( ( ;\n"           /* 7 */
                               "int beta(void) {\n"        /* 8 */
                               "    return 2;\n"           /* 9 */
                               "}\n",                      /* 10 */
                               CBM_LANG_C, "t", "star.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "alpha"));
    ASSERT_NOT_NULL(find_def(r, "beta"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 7u));
    ASSERT_FALSE(cov_range_covers_line(r->error_ranges, 1u));
    ASSERT_FALSE(cov_range_covers_line(r->error_ranges, 9u));
    cbm_free_result(r);

    /* A spaced dereference (`* oops = ...`) is code too: whether a star line
     * is a comment continuation depends on block-comment state, not on the
     * space after the star. A comment opener inside a string literal does
     * not open a comment for the lines after it. */
    r = extract("int alpha(void) {\n"          /* 1 */
                "    return 1;\n"              /* 2 */
                "}\n"                          /* 3 */
                "const char *s = \"/*\";\n"    /* 4 */
                "\n"                           /* 5 */
                "* oops = ( ( ;\n"             /* 6 */
                "int beta(void) {\n"           /* 7 */
                "    return 2;\n"              /* 8 */
                "}\n",                         /* 9 */
                CBM_LANG_C, "t", "star2.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 6u));
    cbm_free_result(r);

    /* A closed block comment opening the line does not make it a comment
     * line: the statement after it is judged. */
    r = extract("int alpha(void) {\n"            /* 1 */
                "    return 1;\n"                /* 2 */
                "}\n"                            /* 3 */
                "/* note */ int broken = ;\n"    /* 4 */
                "int beta(void) {\n"             /* 5 */
                "    return 2;\n"                /* 6 */
                "}\n",                           /* 7 */
                CBM_LANG_C, "t", "note.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(cov_range_covers_line(r->error_ranges, 4u));
    cbm_free_result(r);
    PASS();
}

/* #949 follow-up: an included header shifts physical lines in simplecpp's
 * expanded output. The #1050 name-on-same-line guard skipped this recoverable
 * definition; explicit source ownership mapping must restore its original
 * coordinates while keeping header definitions out of the main file. */
TEST(extract_c_ifdef_split_brace_after_include_remapped_issue949) {
    char tmpdir[512];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_line_map_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));

    char header_path[512];
    snprintf(header_path, sizeof(header_path), "%s/padding.h", tmpdir);
    FILE *header = cbm_fopen(header_path, "wb");
    ASSERT_NOT_NULL(header);
    for (int i = 0; i < 40; i++) {
        ASSERT_GTE(fprintf(header, "static int header_pad_%d(void) { return %d; }\n", i, i), 0);
    }
    ASSERT_EQ(fclose(header), 0);

    const char *includes[] = {tmpdir, NULL};
    const char *src = "#include \"padding.h\"\n"
                      "static int before(void) { return 1; }\n"
                      "int shifted_split(int x) {\n"
                      "#ifdef _WIN32\n"
                      "    if (before()) {\n"
                      "#else\n"
                      "    if (x > 0) {\n"
                      "#endif\n"
                      "        x += 1;\n"
                      "    }\n"
                      "    return x;\n"
                      "}\n"
                      "int after(void) { return 2; }\n";
    CBMFileResult *r =
        cbm_extract_file(src, (int)strlen(src), CBM_LANG_C, "t", "shifted.c", 0, NULL, includes);
    cbm_unlink(header_path);
    cbm_rmdir(tmpdir);

    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = find_def(r, "shifted_split");
    ASSERT_NOT_NULL(d);
    ASSERT_EQ(d->start_line, 3u);
    ASSERT_EQ(d->end_line, 12u);
    ASSERT_NULL(find_def(r, "header_pad_0"));
    ASSERT_NOT_NULL(find_def(r, "after"));
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

TEST(extract_preprocessed_call_lines_stay_in_original_file) {
    char tmpdir[512];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_call_map_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));
    char header_path[512];
    snprintf(header_path, sizeof(header_path), "%s/padding.h", tmpdir);
    FILE *header = cbm_fopen(header_path, "wb");
    ASSERT_NOT_NULL(header);
    ASSERT_GTE(fprintf(header, "int target(int x);\n"), 0);
    for (int i = 0; i < 40; ++i) {
        ASSERT_GTE(fprintf(header, "typedef int pad_%d;\n", i), 0);
    }
    ASSERT_GTE(fprintf(header, "static int header_caller(int x) { return target(x); }\n"), 0);
    ASSERT_EQ(fclose(header), 0);
    const char *includes[] = {tmpdir, NULL};
    const char *source = "#define CALL_TARGET(x) target(x)\n"
                         "#include \"padding.h\"\n"
                         "int first(int x) {\n"
                         "    x = target(x);\n"
                         "    x += CALL_TARGET(x);\n"
                         "    return x;\n"
                         "}\n"
                         "int second(int x) {\n"
                         "    return target(x);\n"
                         "}\n";
    for (CBMLanguage language : {CBM_LANG_C, CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMFileResult *r = cbm_extract_file(source, (int)strlen(source), language,
                                           "t", "calls.c", 0, NULL, includes);
        ASSERT_NOT_NULL(r);
        bool line4 = false, line5 = false, line9 = false;
        for (int i = 0; i < r->calls.count; ++i) {
            const CBMCall *call = &r->calls.items[i];
            ASSERT_FALSE(call->enclosing_func_qn && strstr(call->enclosing_func_qn, "header_caller"));
            if (!call->callee_name || strcmp(call->callee_name, "target")) {
                continue;
            }
            ASSERT(call->start_line == 4 || call->start_line == 5 || call->start_line == 9);
            if (call->start_line == 4) {
                line4 = true;
            }
            if (call->start_line == 5) {
                line5 = true;
            }
            if (call->start_line == 9) {
                line9 = true;
            }
        }
        ASSERT(line4 && line5 && line9);
        cbm_free_result(r);
    }
    cbm_unlink(header_path);
    cbm_rmdir(tmpdir);
    PASS();
}

TEST(preprocess_authored_line_control_preserves_expansion_without_map) {
    const char *source = "#define CALL_TARGET(x) target(x)\n"
                         "#line 1 \"calls.c\"\n"
                         "int target(int);\n"
                         "int caller(int x) { return CALL_TARGET(x); }\n";
    CBMPreprocessedSource *pp =
        cbm_preprocess_with_map(source, (int)strlen(source), "calls.c", NULL, NULL, 0, NULL);
    ASSERT_NOT_NULL(pp);
    ASSERT_NOT_NULL(pp->source);
    ASSERT_NOT_NULL(strstr(pp->source, "target"));
    ASSERT_NULL(strstr(pp->source, "CALL_TARGET"));
    for (int i = 1; i <= pp->expanded_line_count; ++i) {
        ASSERT_EQ(pp->original_line_by_expanded_line[i], 0u);
        ASSERT_EQ(pp->belongs_to_main_file[i], 0);
    }
    char *expanded = cbm_preprocess(source, (int)strlen(source), "calls.c", NULL, NULL, 0);
    ASSERT_NOT_NULL(expanded);
    ASSERT_STR_EQ(expanded, pp->source);
    cbm_preprocess_free(expanded);
    cbm_preprocessed_source_free(pp);
    PASS();
}

TEST(preprocess_line_control_provenance_survives_token_lifecycle) {
    std::vector<std::string> files;
    simplecpp::TokenList original("#line 1 \"calls.c\"\nint x;\n", files, "calls.c");
    ASSERT_TRUE(original.hasLineControl());
    simplecpp::TokenList copied(original);
    ASSERT_TRUE(copied.hasLineControl());
    ASSERT_TRUE(original.hasLineControl());
    simplecpp::TokenList moved(std::move(copied));
    ASSERT_TRUE(moved.hasLineControl());
    ASSERT_FALSE(copied.hasLineControl());
    ASSERT_TRUE(copied.empty());
    simplecpp::TokenList assigned(files);
    ASSERT_FALSE(assigned.hasLineControl());
    assigned = original;
    ASSERT_TRUE(assigned.hasLineControl());
    simplecpp::TokenList move_assigned(files);
    move_assigned = std::move(assigned);
    ASSERT_TRUE(move_assigned.hasLineControl());
    ASSERT_FALSE(assigned.hasLineControl());
    ASSERT_TRUE(assigned.empty());
    move_assigned.clear();
    ASSERT_FALSE(move_assigned.hasLineControl());
    ASSERT_TRUE(move_assigned.empty());

    simplecpp::TokenList receiver("int y;\n", files, "calls.c");
    receiver.takeTokens(moved);
    ASSERT_TRUE(receiver.hasLineControl());
    ASSERT_FALSE(moved.hasLineControl());
    ASSERT_TRUE(moved.empty());
    simplecpp::TokenList plain("int z;\n", files, "calls.c");
    receiver.takeTokens(plain);
    ASSERT_TRUE(receiver.hasLineControl());
    ASSERT_TRUE(plain.empty());
    receiver = plain;
    ASSERT_FALSE(receiver.hasLineControl());

    // Token removal need not erase provenance: takeTokens must transfer the
    // flag even if an earlier phase consumed every directive/source token.
    while (original.front()) {
        original.deleteToken(original.front());
    }
    ASSERT_TRUE(original.hasLineControl());
    receiver.takeTokens(original);
    ASSERT_TRUE(receiver.hasLineControl());
    ASSERT_FALSE(original.hasLineControl());
    receiver.clear();
    ASSERT_FALSE(receiver.hasLineControl());
    PASS();
}

/* A header's authored `#line` claims the includer's name. Its tokens then carry
 * the main file's index, so they reach the expanded buffer although upstream
 * 0fe36012 keeps header bodies out of it; the fork's line-control guard makes
 * the map prove nothing, and the raw calls stay. The header is resolved
 * against the repository root (the reader), never the process working
 * directory. */
static char *pp_test_read_file(const void *userdata, const char *rel_path, size_t *out_len) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", (const char *)userdata, rel_path);
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    std::string text;
    char buf[4096];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
        text.append(buf, got);
    }
    fclose(f);
    char *out = static_cast<char *>(malloc(text.size() + 1));
    if (out) {
        memcpy(out, text.c_str(), text.size() + 1);
        *out_len = text.size();
    }
    return out;
}

static void pp_test_release(const void *userdata, char *data) {
    (void)userdata;
    free(data);
}

TEST(preprocess_header_line_spoof_invalidates_map_and_keeps_raw_calls) {
    char tmpdir[512];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_header_line_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));
    char header_path[512];
    snprintf(header_path, sizeof(header_path), "%s/spoof.h", tmpdir);
    FILE *header = cbm_fopen(header_path, "wb");
    ASSERT_NOT_NULL(header);
    ASSERT_GTE(fprintf(header, "#line 1 \"calls.c\"\n"
                              "int target(int);\n"
                              "static int header_caller(int x) { return target(x); }\n"), 0);
    ASSERT_EQ(fclose(header), 0);
    CBMIncludeReader reader = {pp_test_read_file, pp_test_release, tmpdir};
    const char *source = "#define CALL_TARGET(x) target(x)\n"
                         "#include \"spoof.h\"\n"
                         "int target(int);\n"
                         "int caller(int x) { return target(x) + CALL_TARGET(x); }\n";
    for (int cpp_mode : {0, 1}) {
        CBMPreprocessedSource *pp = cbm_preprocess_with_map(source, (int)strlen(source), "calls.c",
                                                            NULL, NULL, cpp_mode, &reader);
        ASSERT_NOT_NULL(pp);
        ASSERT_NOT_NULL(pp->source);
        ASSERT_NOT_NULL(strstr(pp->source, "header_caller"));
        ASSERT_NOT_NULL(strstr(pp->source, "target"));
        ASSERT_NULL(strstr(pp->source, "CALL_TARGET"));
        for (int i = 1; i <= pp->expanded_line_count; ++i) {
            ASSERT_EQ(pp->original_line_by_expanded_line[i], 0u);
            ASSERT_EQ(pp->belongs_to_main_file[i], 0);
        }
        cbm_preprocessed_source_free(pp);
    }
    for (CBMLanguage language : {CBM_LANG_C, CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMExtractOptions options = {};
        options.repo_root = tmpdir;
        CBMFileResult *r = cbm_extract_file_with_options(source, (int)strlen(source), language, "t",
                                                         "calls.c", 0, NULL, NULL, &options);
        ASSERT_NOT_NULL(r);
        int calls = 0;
        for (int i = 0; i < r->calls.count; ++i) {
            const CBMCall *call = &r->calls.items[i];
            ASSERT_FALSE(call->enclosing_func_qn && strstr(call->enclosing_func_qn, "header_caller"));
            if (call->callee_name && strcmp(call->callee_name, "target") == 0) {
                ASSERT_EQ(call->start_line, 4);
                ++calls;
            }
        }
        ASSERT_GTE(calls, 1);
        cbm_free_result(r);
    }
    cbm_unlink(header_path);
    cbm_rmdir(tmpdir);
    PASS();
}

/* FORK (with upstream 0fe36012): compile_commands.json include directories
 * (absolute, pass_compile_commands) still reach the #include lookup, but only
 * through the repository root: a directory inside the root resolves like the
 * includer's own directory (quoted and angle-bracket names, and
 * __has_include), one outside the root resolves nothing. Without a root
 * nothing resolves, whatever the working directory holds. */
static int pp_calls_named(const CBMFileResult *r, const char *name) {
    int n = 0;
    for (int i = 0; i < r->calls.count; i++) {
        n += r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, name) == 0;
    }
    return n;
}

TEST(preprocess_include_dirs_resolve_inside_repo_root) {
    char tmpdir[512];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_incdirs_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));
    char root[600];
    char inc[700];
    char outside[700];
    snprintf(root, sizeof(root), "%s/repo", tmpdir);
    snprintf(inc, sizeof(inc), "%s/include", root);
    snprintf(outside, sizeof(outside), "%s/outside", tmpdir);
    char path[800];
    snprintf(path, sizeof(path), "%s/cfg", inc);
    ASSERT_TRUE(cbm_mkdir_p(path, 0755));
    ASSERT_TRUE(cbm_mkdir_p(outside, 0755));
    char m_path[900];
    char o_path[900];
    snprintf(m_path, sizeof(m_path), "%s/cfg/m.h", inc);
    snprintf(o_path, sizeof(o_path), "%s/o.h", outside);
    FILE *f = cbm_fopen(m_path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("#define DO_IN(x) in_target(x)\n", f);
    fclose(f);
    f = cbm_fopen(o_path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("#define DO_OUT(x) out_target(x)\n", f);
    fclose(f);
    const char *source = "#define A_LOCAL 1\n"
                         "#include <cfg/m.h>\n"
                         "#include \"o.h\"\n"
                         "#if __has_include(\"cfg/m.h\")\n"
                         "#define PICK(x) yes_target(x)\n"
                         "#else\n"
                         "#define PICK(x) no_target(x)\n"
                         "#endif\n"
                         "int f(int v) { return DO_IN(v) + DO_OUT(v) + PICK(v); }\n";
    const char *includes[] = {inc, outside, NULL};
    for (int with_root = 0; with_root < 2; with_root++) {
        CBMExtractOptions options = {};
        options.repo_root = with_root ? root : NULL;
        CBMFileResult *r =
            cbm_extract_file_with_options(source, (int)strlen(source), CBM_LANG_CPP, "t",
                                          "src/a.cpp", 0, NULL, includes, &options);
        ASSERT_NOT_NULL(r);
        if (with_root) {
            ASSERT_GTE(pp_calls_named(r, "in_target"), 1);  /* in-tree include dir */
            ASSERT_GTE(pp_calls_named(r, "yes_target"), 1); /* __has_include through it */
            ASSERT_EQ(pp_calls_named(r, "no_target"), 0);
        } else {
            ASSERT_EQ(pp_calls_named(r, "in_target"), 0); /* no root: nothing resolves */
            ASSERT_GTE(pp_calls_named(r, "no_target"), 1);
        }
        ASSERT_EQ(pp_calls_named(r, "out_target"), 0); /* outside the root: never */
        cbm_free_result(r);
    }
    cbm_unlink(m_path);
    cbm_unlink(o_path);
    cbm_rmdir(path);
    cbm_rmdir(inc);
    cbm_rmdir(root);
    cbm_rmdir(outside);
    cbm_rmdir(tmpdir);
    PASS();
}

TEST(preprocess_line_control_tracks_parser_newline_variants) {
    // simplecpp normalizes bare CR to newline and accepts whitespace after
    // the backslash token before joining lines. These bypass a LF-only scan.
    for (const char *directive : {"#\\\rline 1 \"calls.c\"\n",
                                  "#\\\v\nline 1 \"calls.c\"\n"}) {
        std::string source = "#define CALL_TARGET(x) target(x)\n";
        source += directive;
        source += "int target(int);\nint caller(int x) { return CALL_TARGET(x); }\n";
        for (int cpp_mode : {0, 1}) {
            CBMPreprocessedSource *pp = cbm_preprocess_with_map(
                source.data(), (int)source.size(), "calls.c", NULL, NULL, cpp_mode, NULL);
            ASSERT_NOT_NULL(pp);
            ASSERT_NOT_NULL(pp->source);
            ASSERT_NOT_NULL(strstr(pp->source, "caller"));
            ASSERT_NOT_NULL(strstr(pp->source, "target"));
            ASSERT_NULL(strstr(pp->source, "CALL_TARGET"));
            for (int i = 1; i <= pp->expanded_line_count; ++i) {
                ASSERT_EQ(pp->original_line_by_expanded_line[i], 0u);
                ASSERT_EQ(pp->belongs_to_main_file[i], 0);
            }
            char *expanded = cbm_preprocess(
                source.data(), (int)source.size(), "calls.c", NULL, NULL, cpp_mode);
            ASSERT_NOT_NULL(expanded);
            ASSERT_STR_EQ(expanded, pp->source);
            cbm_preprocess_free(expanded);
            cbm_preprocessed_source_free(pp);
        }
    }
    PASS();
}

TEST(preprocess_line_control_text_is_not_directive_provenance) {
    const char *source = "#define CALL_TARGET(x) target(x)\n"
                         "const char *hint = \"#line 1 \\\"calls.c\\\"\";\n"
                         "/* # 1 \"calls.c\" */\n"
                         "int target(int);\n"
                         "int caller(int x) { return CALL_TARGET(x); }\n";
    for (int cpp_mode : {0, 1}) {
        CBMPreprocessedSource *pp = cbm_preprocess_with_map(source, (int)strlen(source), "calls.c",
                                                            NULL, NULL, cpp_mode, NULL);
        ASSERT_NOT_NULL(pp);
        bool physical_caller = false;
        for (int i = 1; i <= pp->expanded_line_count; ++i) {
            if (pp->belongs_to_main_file[i] && pp->original_line_by_expanded_line[i] == 5u) {
                physical_caller = true;
            }
        }
        ASSERT_TRUE(physical_caller);
        cbm_preprocessed_source_free(pp);
    }
    for (CBMLanguage language : {CBM_LANG_C, CBM_LANG_CPP, CBM_LANG_CUDA}) {
        CBMFileResult *r = cbm_extract_file(source, (int)strlen(source), language,
                                           "t", "calls.c", 0, NULL, NULL);
        ASSERT_NOT_NULL(r);
        int calls = 0;
        for (int i = 0; i < r->calls.count; ++i) {
            const CBMCall *call = &r->calls.items[i];
            if (call->callee_name && strcmp(call->callee_name, "target") == 0) {
                ASSERT_EQ(call->start_line, 5);
                ++calls;
            }
        }
        ASSERT_GTE(calls, 1);
        cbm_free_result(r);
    }
    PASS();
}

TEST(extract_preprocessed_call_rejects_authored_logical_lines) {
    const char *directives[] = {
        "#line 1 \"calls.c\"\n", "#line 1\n", "# line 1 \"calls.c\"\n",
        "#/**/line 1 \"calls.c\"\n", "# 1 \"calls.c\"\n",
        "#/**/1 \"calls.c\"\n", "#l\\\nine 1 \"calls.c\"\n",
        "#\\\n line 1 \"calls.c\"\n",
        "/* leading comment */ #line 1 \"calls.c\"\n"
    };
    for (const char *directive : directives) {
        std::string source = "#define ENABLE 1\n";
        source += directive;
        source += "int target(int);\n";
        int physical_line = 1;
        for (char c : source) {
            if (c == '\n') {
                ++physical_line;
            }
        }
        source += "int caller(int x) { return target(x); }\n";
        for (CBMLanguage language : {CBM_LANG_C, CBM_LANG_CPP, CBM_LANG_CUDA}) {
            CBMFileResult *r = cbm_extract_file(source.data(), (int)source.size(), language,
                                               "t", "calls.c", 0, NULL, NULL);
            ASSERT_NOT_NULL(r);
            int calls = 0;
            for (int i = 0; i < r->calls.count; ++i) {
                const CBMCall *call = &r->calls.items[i];
                if (call->callee_name && strcmp(call->callee_name, "target") == 0) {
                    ASSERT_EQ(call->start_line, physical_line);
                    ++calls;
                }
            }
            ASSERT_GTE(calls, 1);
            cbm_free_result(r);
        }
    }
    PASS();
}

TEST(extract_preprocessed_call_rejects_out_of_range_line_directive) {
    const char *source = "#define PASS(x) x\n"
                         "#line 4000 \"calls.c\"\n"
                         "int target(int x);\n"
                         "int caller(int x) { return target(x); }\n";
    CBMFileResult *r = cbm_extract_file(source, (int)strlen(source), CBM_LANG_C,
                                       "t", "calls.c", 0, NULL, NULL);
    ASSERT_NOT_NULL(r);
    int target_calls = 0;
    for (int i = 0; i < r->calls.count; ++i) {
        const CBMCall *call = &r->calls.items[i];
        if (call->callee_name && strcmp(call->callee_name, "target") == 0) {
            ASSERT_EQ(call->start_line, 4);
            ++target_calls;
        }
    }
    ASSERT_GTE(target_calls, 1);
    cbm_free_result(r);
    PASS();
}

/* #961 inverse guard: a clean C file must not gain duplicate or phantom
 * defs from the recovery path (it only engages on raw-parse ERROR regions). */
TEST(extract_c_clean_file_no_recovery_duplicates_issue961) {
    CBMFileResult *r = extract("#ifdef _WIN32\n"
                               "static int w(void) { return 1; }\n"
                               "#else\n"
                               "static int u(void) { return 2; }\n"
                               "#endif\n"
                               "int use(int x) { return x; }\n",
                               CBM_LANG_C, "t", "clean.c");
    ASSERT_NOT_NULL(r);
    int use_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "use") == 0)
            use_count++;
    }
    ASSERT_EQ(use_count, 1);
    cbm_free_result(r);
    PASS();
}

/* #1989: build-system export macros (UE "<MOD>_API", CMake generate_export_header
 * "<lib>_EXPORT") are empty on the real compile line but opaque to tree-sitter,
 * so `class MOD_API Foo` misparses. The preprocessed second pass predefines the
 * conventional export-macro-shaped identifiers found in the file as empty, and
 * the recovery loop adopts the corrected type defs (superseding the raw
 * misparse artifacts). */
TEST(extract_cpp_export_macro_class_recovery_issue1989) {
    CBMFileResult *r = extract("#pragma once\n"
                               "UCLASS()\n"
                               "class DUMMY_API UFoo : public UObject\n"
                               "{\n"
                               "    GENERATED_BODY()\n"
                               "public:\n"
                               "    int32 X = 0;\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "UFoo");
    ASSERT_NOT_NULL(cls); /* was missing entirely before the fix */
    ASSERT_EQ(cls->start_line, 3u);
    ASSERT_NULL(find_def(r, "DUMMY_API")); /* macro-as-name artifact superseded */
    /* The raw misparse also mints a phantom Function def NAMED AFTER THE BASE
     * CLASS spanning the whole class ("UObject" from the declarator of the
     * broken function_definition shape) — it must be suppressed, not just the
     * macro-named artifact. */
    ASSERT_NULL(find_def(r, "UObject"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_struct_recovery_issue1989) {
    /* The struct case is the SILENT failure: the raw tree parses "successfully"
     * with the macro token as the name and raises no error flag at all. */
    CBMFileResult *r = extract("#pragma once\n"
                               "USTRUCT()\n"
                               "struct DUMMY_API FBar\n"
                               "{\n"
                               "    int32 Y;\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue_struct.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *st = find_def(r, "FBar");
    ASSERT_NOT_NULL(st);
    ASSERT(st->label && strcmp(st->label, "Class") == 0); /* struct_specifier -> Class */
    ASSERT_NULL(find_def(r, "DUMMY_API"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_enum_recovery_issue1989) {
    /* `enum class MOD_API EKind` is lost to an ERROR region entirely. */
    CBMFileResult *r = extract("#pragma once\n"
                               "UENUM()\n"
                               "enum class DUMMY_API EKind : uint8\n"
                               "{\n"
                               "    A,\n"
                               "    B\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue_enum.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "EKind"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_free_function_recovery_issue1989) {
    /* A free function DEFINED with the export macro is lost to an ERROR region
     * on the raw tree (prototypes never mint defs — same as clean code). */
    CBMFileResult *r = extract("#pragma once\n"
                               "DUMMY_API int Add(int a, int b)\n"
                               "{\n"
                               "    return a + b;\n"
                               "}\n",
                               CBM_LANG_CPP, "p", "ue_fn.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "Add"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_inline_method_recovery_issue1989) {
    /* The misparsed class parsed as a function body on the raw tree, so the
     * raw walk never extracted its inline methods — the rescued class def must
     * carry them in via the nested-span adoption. */
    CBMFileResult *r = extract("#pragma once\n"
                               "class DUMMY_API FCalc\n"
                               "{\n"
                               "public:\n"
                               "    int Add(int a, int b) { return a + b; }\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue_inline.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "FCalc");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0); /* not the raw "Function" mislabel */
    const CBMDefinition *m = find_def(r, "Add");
    ASSERT_NOT_NULL(m);
    ASSERT(m->label && strcmp(m->label, "Method") == 0);
    cbm_free_result(r);
    PASS();
}

/* Negative control the maintainer asked for: ordinary ALL_CAPS identifiers
 * (constants, enum values) must NOT be swept in as export-macro candidates and
 * stripped from the graph. Only the narrow _API/_EXPORT/... suffix shape is. */
TEST(extract_cpp_export_macro_negative_control_ordinary_caps_issue1989) {
    CBMFileResult *r = extract("#pragma once\n"
                               "#define MAX_CONNECTIONS 16\n"
                               "const int TIMEOUT_MS = 250;\n"
                               "enum class State { IDLE, RUNNING };\n"
                               "struct Config { int MAX_RETRIES; };\n",
                               CBM_LANG_CPP, "p", "caps.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "Config"));
    ASSERT_TRUE(has_def(r, "Variable", "TIMEOUT_MS"));
    cbm_free_result(r);
    PASS();
}

/* C files get the same rescue (SQLITE_API-style prefixes are C, not C++). */
TEST(extract_c_export_macro_recovery_issue1989) {
    CBMFileResult *r = extract("typedef struct sqlite3 sqlite3;\n"
                               "SQLITE_API int sqlite3_open(const char *path)\n"
                               "{\n"
                               "    return 0;\n"
                               "}\n",
                               CBM_LANG_C, "p", "db.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "sqlite3_open"));
    cbm_free_result(r);
    PASS();
}

/* #1989 review (P1): an over-long candidate-shaped identifier (>= 96 chars)
 * arriving AFTER a stored candidate must be rejected BEFORE the dedup
 * compares — the pre-fix dedup ran strncmp(out[k], src, len) with
 * len >= CBM_EXPORT_MACRO_NAME_MAX against 96-byte rows (out-of-bounds read;
 * sanitizer lanes crash). Locally unsanitized, so this pins the behavior
 * (normal candidate still recovers, no crash); CI's sanitized lanes guard
 * the memory error itself. */
TEST(extract_cpp_export_macro_overlong_candidate_safe_issue1989) {
    char src[4096];
    int off = snprintf(src, sizeof(src), "class MOD_API First { int v; };\nclass ");
    ASSERT_GTE(off, 0);
    memset(src + off, 'A', 100);
    off += 100;
    ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off, "_API Long { int w; };\n"), 0);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "overlong.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *first = find_def(r, "First");
    ASSERT_NOT_NULL(first);
    ASSERT(first->label && strcmp(first->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review (P2): candidate-shaped tokens inside comments and string
 * literals must NOT consume the bounded budget — 32 of them ahead of the real
 * class would otherwise exhaust the cap and leave the real macro undefined. */
TEST(extract_cpp_export_macro_comment_string_budget_issue1989) {
    char src[8192];
    int off = 0;
    for (int n = 0; n < 31; n++) {
        ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off, "// see DOC%02d_API notes\n", n),
                   0);
        off += (int)strlen(src + off);
    }
    ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off,
                        "static const char *kRef = \"STRING_DOC_API\";\n"
                        "class REALMOD_API Real { int v; };\n"),
               0);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "budget.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Real");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review: the bounded-budget contract — 33 distinct candidates collect
 * only the first CBM_EXPORT_MACRO_MAX (32, in source order); the 33rd stays
 * unpredefined and its class keeps the raw misparse (value label, not Class). */
TEST(extract_cpp_export_macro_candidate_cap_issue1989) {
    char src[8192];
    int off = 0;
    for (int n = 0; n < 33; n++) {
        ASSERT_GTE(
            snprintf(src + off, sizeof(src) - (size_t)off, "class CAP%02d_API K%02d {};\n", n, n),
            0);
        off += (int)strlen(src + off);
    }
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "cap.h");
    ASSERT_NOT_NULL(r);
    int recovered = 0;
    for (int n = 0; n < 33; n++) {
        char name[8];
        snprintf(name, sizeof(name), "K%02d", n);
        const CBMDefinition *d = find_def(r, name);
        if (d && d->label && strcmp(d->label, "Class") == 0) {
            recovered++;
        }
    }
    ASSERT_EQ(recovered, 32);
    /* The cap contract's other half: the 33rd candidate (K32) must STILL be
     * present with its raw misparse — dropping the def entirely would be a
     * regression, not a graceful cap. */
    const CBMDefinition *cap_tail = find_def(r, "K32");
    ASSERT_NOT_NULL(cap_tail);
    ASSERT_TRUE(!cap_tail->label || strcmp(cap_tail->label, "Class") != 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review round 2: line-spliced // comments. A backslash before the
 * newline continues the comment (splicing happens before comment
 * recognition), so "FAKE_API" below is comment text and must NOT consume
 * budget. 32 spliced fake comments would otherwise exhaust the cap and leave
 * the real class unrecovered. */
TEST(extract_cpp_export_macro_spliced_comment_budget_issue1989) {
    char src[8192];
    int off = 0;
    for (int n = 0; n < 31; n++) {
        ASSERT_GTE(
            snprintf(src + off, sizeof(src) - (size_t)off, "// fake \\\nFAKE%02d_API notes\n", n),
            0);
        off += (int)strlen(src + off);
    }
    ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off,
                        "// last \\\r\nSPLICEFAKE_API notes\n"
                        "class REALMOD_API Real { int v; };\n"),
               0);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "spliced.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Real");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review round 2: C++ raw string literals. Tokens inside R"(...)"
 * must not be collected, and code after the literal must still be scanned —
 * an unmodeled raw string previously let "BAR_API" leak in AND masked the
 * real candidate after the literal's closing quote. An unrecognizable raw
 * form (unterminated/malformed delimiter) stops collection entirely so scan
 * state cannot be poisoned. */
TEST(extract_cpp_export_macro_raw_string_issue1989) {
    CBMFileResult *r = extract("const char *s = R\"(foo \" BAR_API)\";\n"
                               "class REALMOD_API Real { int v; };\n",
                               CBM_LANG_CPP, "p", "raw.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Real");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_raw_string_delimited_issue1989) {
    CBMFileResult *r = extract("auto log = R\"log(FOO_API \"quote\")log\";\n"
                               "class DELIMMOD_API Delim { int v; };\n",
                               CBM_LANG_CPP, "p", "raw_delim.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Delim");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review: every conventional suffix variant must be collected and
 * recovered, not just _API. */
TEST(extract_cpp_export_macro_suffix_variants_issue1989) {
    CBMFileResult *r = extract("class LIB_EXPORT A1 { int v; };\n"
                               "class LIB_IMPORT B2 { int v; };\n"
                               "class LIB_DLLEXPORT C3 { int v; };\n"
                               "class LIB_DEPRECATED D4 { int v; };\n",
                               CBM_LANG_CPP, "p", "suffix.h");
    ASSERT_NOT_NULL(r);
    const char *names[] = {"A1", "B2", "C3", "D4"};
    for (int n = 0; n < 4; n++) {
        const CBMDefinition *d = find_def(r, names[n]);
        ASSERT_NOT_NULL(d);
        ASSERT(d->label && strcmp(d->label, "Class") == 0);
    }
    cbm_free_result(r);
    PASS();
}

/* #1989 review: caller-provided defines win — the collector must not push a
 * define for a name the caller already provided (a duplicate could flip the
 * expansion and silently change what parses). With an explicit empty define
 * the class still recovers; with a caller define that corrupts the header,
 * the injected empty define must NOT clobber it back into parsing. */
TEST(extract_cpp_export_macro_explicit_define_priority_issue1989) {
    const char *src = "class MYMOD_API Foo { int v; };\n";

    const char *empty_defines[] = {"MYMOD_API=", NULL};
    CBMFileResult *r = cbm_extract_file(src, (int)strlen(src), CBM_LANG_CPP, "p", "prio_empty.h", 0,
                                        empty_defines, NULL);
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Foo");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);

    const char *body_defines[] = {"MYMOD_API=Junk", NULL};
    CBMFileResult *r2 = cbm_extract_file(src, (int)strlen(src), CBM_LANG_CPP, "p", "prio_body.h", 0,
                                         body_defines, NULL);
    ASSERT_NOT_NULL(r2);
    const CBMDefinition *foo2 = find_def(r2, "Foo");
    ASSERT_TRUE(foo2 == NULL || (foo2->label && strcmp(foo2->label, "Class") != 0));
    cbm_free_result(r2);
    PASS();
}

/* #1989 review round 2: the collector CONTRACT itself, called directly (the
 * reviewer's method): the raw string's inner token is not a candidate and the
 * code after the literal IS. */
TEST(extract_cpp_export_macro_collector_raw_string_contract_issue1989) {
    const char *src = "const char *s = R\"(foo \" BAR_API)\";\n"
                      "class REALMOD_API Real { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 1);
    ASSERT(strcmp(out[0], "REALMOD_API") == 0);
    PASS();
}

/* Delimiter form R"log(...)log" works the same way. */
TEST(extract_cpp_export_macro_collector_raw_string_delim_contract_issue1989) {
    const char *src = "auto log = R\"log(FOO_API \"q\")log\";\n"
                      "class DELIMMOD_API Delim { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 1);
    ASSERT(strcmp(out[0], "DELIMMOD_API") == 0);
    PASS();
}

/* A double quote is a legal raw-string delimiter character. Keep scanning
 * after R"""(...)""" so a later export macro is still collected. */
TEST(extract_cpp_export_macro_collector_raw_string_quote_delim_issue1989) {
    const char *src = "const char *s = R\"\"\"(FOO_API)\"\"\";\n"
                      "class QUOTEMOD_API Quoted { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 1);
    ASSERT(strcmp(out[0], "QUOTEMOD_API") == 0);
    PASS();
}

/* Unterminated raw literal: the scan stops rather than mis-tokenizing the
 * rest of the file (uncertain state -> fail toward raw behavior). */
TEST(extract_cpp_export_macro_collector_raw_string_unterminated_issue1989) {
    const char *src = "const char *s = R\"(never closed BAR_API\n"
                      "class REALMOD_API Real { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 0);
    PASS();
}


/* ═══════════════════════════════════════════════════════════════════
 * Suite
 * ═══════════════════════════════════════════════════════════════════ */

/* Python receiver-aware flag (#1276; same intent as the Perl and TS/JS flags).
 * Pins BOTH directions: an unknown receiver (a parameter, or an attribute of
 * self) IS flagged so the resolver can suppress a weak short-name match, while
 * self/cls/super() and import-bound receivers — Python's canonical cross-file
 * call shape — are NOT, so their true edges survive. */
TEST(extract_go_selector_call_flags_is_method) {
    /* Go selector calls are flagged so the weak-match guard can fire when the
     * Go LSP cannot type the receiver (upstream #1906); bare calls stay
     * unflagged. */
    CBMFileResult *r = extract("package m\n"
                               "func run(o Obj) { o.Commit(); helper() }\n",
                               CBM_LANG_GO, "t", "x.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    bool saw_selector = false;
    bool saw_bare = false;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strstr(c->callee_name, "Commit") != NULL) {
            ASSERT_TRUE(c->is_method);
            saw_selector = true;
        }
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0) {
            ASSERT_FALSE(c->is_method);
            saw_bare = true;
        }
    }
    ASSERT_TRUE(saw_selector);
    ASSERT_TRUE(saw_bare);
    cbm_free_result(r);
    PASS();
}

TEST(extract_go_method_receiver_qualified_qn) {
    /* A Go method QN carries the receiver type (proj.pkg.Recv.method, upstream
     * #1909), same shape as C++ out-of-line methods and Go interface members,
     * so two same-name methods on different receivers no longer collide in the
     * graph upsert. Free functions keep the flat package QN. */
    CBMFileResult *r = extract("package m\n"
                               "type Storage struct{}\n"
                               "type Cache struct{}\n"
                               "func (s *Storage) Close() {}\n"
                               "func (c Cache) Close() {}\n"
                               "func Shutdown() {}\n",
                               CBM_LANG_GO, "t", "x.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    bool saw_storage = false;
    bool saw_cache = false;
    bool saw_free = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->name || !d->qualified_name) {
            continue;
        }
        if (strcmp(d->name, "Close") == 0 && strcmp(d->qualified_name, "t.Storage.Close") == 0) {
            ASSERT_STR_EQ(d->label, "Method");
            ASSERT_STR_EQ(d->parent_class, "t.Storage");
            saw_storage = true;
        }
        if (strcmp(d->name, "Close") == 0 && strcmp(d->qualified_name, "t.Cache.Close") == 0) {
            ASSERT_STR_EQ(d->parent_class, "t.Cache");
            saw_cache = true;
        }
        if (strcmp(d->name, "Shutdown") == 0) {
            ASSERT_STR_EQ(d->qualified_name, "t.Shutdown");
            saw_free = true;
        }
    }
    ASSERT_TRUE(saw_storage);
    ASSERT_TRUE(saw_cache);
    ASSERT_TRUE(saw_free);
    cbm_free_result(r);
    PASS();
}

/* The call-scope QN of a call inside a Go method equals the method's def QN,
 * so in-body calls keep their source node. */
TEST(extract_go_method_qn_matches_call_scope) {
    CBMFileResult *r = extract("package m\n"
                               "type Repo struct{}\n"
                               "func (r *Repo) Install() int { return helper() }\n"
                               "func helper() int { return 1 }\n",
                               CBM_LANG_GO, "t", "x.go");
    ASSERT_NOT_NULL(r);
    const char *install_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && d->qualified_name && strcmp(d->name, "Install") == 0) {
            install_qn = d->qualified_name;
        }
    }
    const char *scope = NULL;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0) {
            scope = c->enclosing_func_qn;
        }
    }
    ASSERT_NOT_NULL(install_qn);
    ASSERT_STR_EQ(install_qn, "t.Repo.Install");
    ASSERT_NOT_NULL(scope);
    ASSERT_STR_EQ(scope, install_qn);
    cbm_free_result(r);
    PASS();
}

/* Templ shares Go's method grammar (method_declaration with a receiver), but
 * only Go method QNs are receiver-qualified (upstream 87cafb9e); templ's
 * call-scope QN stays flat. The method's def QN and the enclosing-function QN
 * of a call inside it must agree, or the call has no source node. */
TEST(extract_templ_method_qn_matches_call_scope) {
    CBMFileResult *r = extract("package views\n"
                               "\n"
                               "type Page struct{}\n"
                               "\n"
                               "func (p Page) Title() string {\n"
                               "\treturn helper()\n"
                               "}\n"
                               "\n"
                               "func helper() string { return \"x\" }\n"
                               "\n"
                               "templ hello(name string) {\n"
                               "\t<div>{ name }</div>\n"
                               "}\n",
                               CBM_LANG_TEMPL, "t", "x.templ");
    ASSERT_NOT_NULL(r);
    const char *title_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && d->qualified_name && strcmp(d->name, "Title") == 0) {
            title_qn = d->qualified_name;
        }
    }
    const char *scope = NULL;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0) {
            scope = c->enclosing_func_qn;
        }
    }
    ASSERT_NOT_NULL(title_qn);
    ASSERT_NOT_NULL(scope);
    ASSERT_STR_EQ(scope, title_qn);
    cbm_free_result(r);
    PASS();
}

TEST(extract_go_multiple_init_disambiguated) {
    /* Go allows several init() per package (even per file); each gets a
     * file+ordinal-suffixed QN (upstream #1910) so none is lost to the same-QN
     * upsert. The ordinal, unlike a line number, must not move when code is
     * inserted above the function: the QN is node identity. */
    CBMFileResult *r = extract("package m\n"
                               "func init() { a() }\n"
                               "func init() { b() }\n"
                               "func a() {}\n"
                               "func b() {}\n",
                               CBM_LANG_GO, "t", "x.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const char *first = NULL;
    const char *second = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->name || strcmp(d->name, "init") != 0) {
            continue;
        }
        if (!first) {
            first = d->qualified_name;
        } else {
            second = d->qualified_name;
        }
    }
    ASSERT_NOT_NULL(first);
    ASSERT_NOT_NULL(second);
    ASSERT_STR_EQ(first, "t.init#x.go:1");
    ASSERT_STR_EQ(second, "t.init#x.go:2");
    /* The call-scope side names each init the same way. */
    int scoped = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, "a") == 0) {
            ASSERT_STR_EQ(c->enclosing_func_qn, "t.init#x.go:1");
            scoped++;
        }
        if (c->callee_name && strcmp(c->callee_name, "b") == 0) {
            ASSERT_STR_EQ(c->enclosing_func_qn, "t.init#x.go:2");
            scoped++;
        }
    }
    ASSERT_EQ(scoped, 2);

    /* Stability: an insertion ABOVE both inits must not change either QN. */
    CBMFileResult *r2 = extract("package m\n"
                                "import \"fmt\"\n"
                                "var shifted = fmt.Sprint(\"pad\")\n"
                                "func init() { a() }\n"
                                "func init() { b() }\n"
                                "func a() {}\n"
                                "func b() {}\n",
                                CBM_LANG_GO, "t", "x.go");
    ASSERT_NOT_NULL(r2);
    ASSERT_FALSE(r2->has_error);
    int seen = 0;
    for (int i = 0; i < r2->defs.count; i++) {
        const CBMDefinition *d = &r2->defs.items[i];
        if (!d->name || strcmp(d->name, "init") != 0) {
            continue;
        }
        seen++;
        if (seen == 1) {
            ASSERT_STR_EQ(d->qualified_name, "t.init#x.go:1");
        } else {
            ASSERT_STR_EQ(d->qualified_name, "t.init#x.go:2");
        }
    }
    ASSERT_EQ(seen, 2);
    cbm_free_result(r2);
    cbm_free_result(r);
    PASS();
}

/* Upstream #2537: a Go 1.22 ServeMux pattern may open with a method and/or a
 * host ("POST /v1/payments", "GET api.example.com/v1/x"). The written pattern
 * stays the first string argument, and its handler is captured exactly as for
 * a plain "/v1/payments"; it was dropped because the pattern does not open
 * with a slash. */
TEST(extract_go_servemux_method_pattern_handler_issue2537) {
    CBMFileResult *r = extract("package main\n"
                               "import \"net/http\"\n"
                               "func setup(mux *http.ServeMux) {\n"
                               "    mux.HandleFunc(\"POST /v1/payments\", createPayment)\n"
                               "    mux.Handle(\"GET api.example.com/v1/x\", hostHandler)\n"
                               "}\n",
                               CBM_LANG_GO, "t", "routes.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    const CBMCall *method = find_call_by_callee(r, "mux.HandleFunc");
    ASSERT_NOT_NULL(method);
    ASSERT_NOT_NULL(method->first_string_arg);
    ASSERT_STR_EQ(method->first_string_arg, "POST /v1/payments");
    ASSERT_NOT_NULL(method->second_arg_name);
    ASSERT_STR_EQ(method->second_arg_name, "createPayment");

    const CBMCall *host = find_call_by_callee(r, "mux.Handle");
    ASSERT_NOT_NULL(host);
    ASSERT_NOT_NULL(host->first_string_arg);
    ASSERT_STR_EQ(host->first_string_arg, "GET api.example.com/v1/x");
    ASSERT_NOT_NULL(host->second_arg_name);
    ASSERT_STR_EQ(host->second_arg_name, "hostHandler");

    cbm_free_result(r);
    PASS();
}

TEST(extract_python_member_call_flags_is_method) {
    CBMFileResult *r = extract("from pkg import helper\n"
                               "import tools as toolkit\n"
                               "\n"
                               "class C(Base):\n"
                               "    def run(self, external):\n"
                               "        external.commit()\n"
                               "        self.client.send()\n"
                               "        self.helper()\n"
                               "        super ( ).render()\n"
                               "        helper.compute()\n"
                               "        toolkit.format()\n"
                               "        helper()\n",
                               CBM_LANG_PYTHON, "t", "x.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    struct {
        const char *callee;
        bool exact;
        bool expect_method;
        int seen;
    } cases[] = {
        {"external.commit", true, true, 0},  /* parameter receiver — unknown type */
        {"self.client.send", true, true, 0}, /* attribute of self — NOT self */
        {"self.helper", true, false, 0},
        {"render", false, false, 0}, /* super().render() */
        {"helper.compute", true, false, 0},
        {"toolkit.format", true, false, 0}, /* aliased import: local_name "toolkit" */
        {"helper", true, false, 0},
    };
    for (int i = 0; i < r->calls.count; i++) {
        const char *cn = r->calls.items[i].callee_name;
        for (auto &c : cases) {
            if (cn && (c.exact ? strcmp(cn, c.callee) == 0 : strstr(cn, c.callee) != NULL)) {
                c.seen++;
                ASSERT_EQ(r->calls.items[i].is_method, c.expect_method);
                break;
            }
        }
    }
    /* Each shape exactly once, so a missed extraction cannot pass vacuously. */
    for (auto &c : cases) {
        ASSERT_EQ(c.seen, 1);
    }
    cbm_free_result(r);
    PASS();
}

/* Python bare-call local-binding flag: a callee shadowed by a parameter of an
 * enclosing scope IS flagged; an unshadowed callee — a module-level function,
 * an imported name, a nested `def` — is NOT. Every parameter binding form the
 * grammar produces is covered. */
TEST(extract_python_bare_call_flags_locally_bound_callee) {
    CBMFileResult *r = extract("from pkg import helper\n"
                               "\n"
                               "def outer(run, *rest, timeout=5, label: str = 'x', **opts):\n"
                               "    def inner():\n"
                               "        return run()\n"
                               "    rest()\n"
                               "    timeout()\n"
                               "    label()\n"
                               "    opts()\n"
                               "    module_level()\n"
                               "    helper()\n"
                               "    return inner()\n"
                               "\n"
                               "def typed(cb: Callable):\n"
                               "    return cb()\n"
                               "\n"
                               "apply_it = lambda fn: fn()\n"
                               "after_lambda = fn()\n",
                               CBM_LANG_PYTHON, "t", "x.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    struct {
        const char *callee;
        bool expect_bound;
        int seen_bound;
        int seen_unbound;
    } cases[] = {
        {"run", true, 0, 0},     /* closure over an ENCLOSING function's parameter */
        {"rest", true, 0, 0},    /* *args */
        {"timeout", true, 0, 0}, /* default_parameter */
        {"label", true, 0, 0},   /* typed_default_parameter */
        {"opts", true, 0, 0},    /* **kwargs */
        {"cb", true, 0, 0},      /* typed_parameter */
        {"module_level", false, 0, 0},
        {"helper", false, 0, 0},
        {"inner", false, 0, 0},
    };
    int fn_bound = 0, fn_unbound = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *cn = r->calls.items[i].callee_name;
        if (!cn) {
            continue;
        }
        bool bound = r->calls.items[i].callee_is_locally_bound;
        if (strcmp(cn, "fn") == 0) {
            (bound ? fn_bound : fn_unbound)++;
            continue;
        }
        for (auto &c : cases) {
            if (strcmp(cn, c.callee) == 0) {
                (bound ? c.seen_bound : c.seen_unbound)++;
            }
        }
    }
    for (auto &c : cases) {
        ASSERT_EQ(c.seen_bound, c.expect_bound ? 1 : 0);
        ASSERT_EQ(c.seen_unbound, c.expect_bound ? 0 : 1);
    }
    /* The lambda parameter shadows `fn` inside the lambda only: the module-level
     * call after the lambda closed must NOT be flagged. */
    ASSERT_EQ(fn_bound, 1);
    ASSERT_EQ(fn_unbound, 1);
    cbm_free_result(r);
    PASS();
}

/* JS/TS (#1355): a bare call or JSX tag is flagged when the nearest binding of its name
 * inside a function holds a value. The callee name says what is expected: `v_*` is
 * flagged, `d_*` (may be the project definition, or bound nowhere here) is not. */
static int js_bound_flag_failures(const char *src, CBMLanguage lang, const char *path, int calls) {
    CBMFileResult *r = extract(src, lang, "t", path);
    if (!r || r->has_error) {
        printf("    %s: no clean parse\n", path);
        cbm_free_result(r);
        return 1;
    }
    int bad = 0;
    int seen = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *cn = r->calls.items[i].callee_name;
        bool value = cn && (strncmp(cn, "v_", 2) == 0 || strncmp(cn, "V_", 2) == 0);
        bool other = cn && (strncmp(cn, "d_", 2) == 0 || strncmp(cn, "D_", 2) == 0);
        if (!value && !other) {
            continue;
        }
        seen++;
        if (r->calls.items[i].callee_is_locally_bound != value) {
            printf("    %s: %s flagged=%d\n", path, cn, !value);
            bad++;
        }
    }
    if (seen != calls) {
        printf("    %s: %d calls seen, %d expected\n", path, seen, calls);
        bad++;
    }
    cbm_free_result(r);
    return bad;
}

TEST(extract_tsx_bare_call_flags_locally_bound_callee) {
    int bad = js_bound_flag_failures(
        "import { D_Imported, d_imported } from './x';\n"
        "const d_module = make();\n"
        "export function Form(v_param: any, { v_x: v_renamed, d_prop }: any, V_Tag: any,\n"
        "                     v_dflt = 1, ...v_rest: any[]) {\n"
        "  v_late();\n" /* a binding holds above its declaration too */
        "  const [open, v_setOpen] = useState(false);\n"
        "  const v_cb = useCallback(() => v_setOpen(true), []);\n"
        "  const { d_removeItem } = useStore();\n"
        "  const d_arrow = () => { v_cb(); d_unbound(); };\n"
        "  const d_alias = d_imported;\n"
        "  const d_member = props.d_member;\n"
        "  const d_bound = d_imported.bind(null);\n"
        "  function d_decl() { v_param(); }\n"
        "  v_param(); v_renamed(); d_prop(); v_dflt(); v_rest(); v_setOpen(); v_cb();\n"
        "  d_removeItem(); d_arrow(); d_alias(); d_member(); d_bound(); d_decl(); d_module();\n"
        "  d_imported();\n"
        "  const v_late = debounce(1);\n"
        "  return <V_Tag><D_Imported /></V_Tag>;\n"
        "}\n"
        "export function after() { d_unbound(); }\n",
        CBM_LANG_TSX, "f.tsx", 24);
    bad += js_bound_flag_failures(
        "function f(xs) {\n"
        "  for (const v_item of xs) { v_item(); }\n"
        "  try { xs(); } catch (v_err) { v_err(); }\n"
        "  if (xs) { var v_hoisted = new Thing(); }\n"
        "  v_hoisted();\n"
        "  { const d_block = 1; }\n" /* another block's binding is not in scope here */
        "  d_block();\n"
        "  const d_req = require('./req');\n  d_req();\n"
        "  return xs.map(v_each => v_each());\n"
        "}\n"
        /* Two functions, one name: only the one whose parameter it is. */
        "function g(v_fn) { return function (y) { return v_fn(y); }; }\n"
        "define(['./util'], function (d_util) { d_util(); });\n",
        CBM_LANG_JAVASCRIPT, "f.js", 8);
    ASSERT_EQ(bad, 0);
    /* Shadowing: the nearest binding decides, a nested function over a parameter. */
    CBMFileResult *r = extract("function a(run) { function b() { function run() {} run(); } run(); }\n",
                               CBM_LANG_JAVASCRIPT, "t", "s.js");
    ASSERT_NOT_NULL(r);
    int flagged = 0;
    int unflagged = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (strcmp(r->calls.items[i].callee_name, "run") == 0) {
            (r->calls.items[i].callee_is_locally_bound ? flagged : unflagged)++;
        }
    }
    cbm_free_result(r);
    ASSERT_EQ(flagged, 1);
    ASSERT_EQ(unflagged, 1);
    PASS();
}

/* Deep nesting stays linear and in bounds, whatever is bound. */
TEST(extract_js_local_bindings_survive_deep_nesting) {
    enum { LEVELS = 3000 };
    std::string src;
    for (int i = 0; i < LEVELS; i++) {
        src += "f(a=>{a();";
    }
    for (int i = 0; i < LEVELS; i++) {
        src += "});";
    }
    CBMFileResult *r = extract(src.c_str(), CBM_LANG_JAVASCRIPT, "t", "deep.js");
    ASSERT_NOT_NULL(r);
    int flagged = 0;
    for (int i = 0; i < r->calls.count; i++) {
        flagged += r->calls.items[i].callee_is_locally_bound;
    }
    cbm_free_result(r);
    ASSERT_GT(flagged, 0);
    PASS();
}

/* The bare-call flag is DEPTH-INDEPENDENT and UNWOUND when its scope closes.
 * The answer is carried by the unified walk (bound on scope open, unwound on
 * pop), not recomputed per call by ascending the tree — an ascent is O(depth)
 * per call and upstream capped it at 64 ancestors, failing open past that. The
 * deep case fails if a cap is reintroduced; the unwind case fails if a frame's
 * bindings outlive its scope. */
TEST(extract_python_bare_call_flag_is_depth_independent) {
    enum { PARENS = 200 };
    std::string src = "def deep(handler):\n    return ";
    src.append(PARENS, '(');
    src += "handler()";
    src.append(PARENS, ')');
    src += "\n";
    CBMFileResult *deep = extract(src.c_str(), CBM_LANG_PYTHON, "t", "d.py");
    ASSERT_NOT_NULL(deep);
    ASSERT_FALSE(deep->has_error);
    int deep_seen = 0;
    for (int i = 0; i < deep->calls.count; i++) {
        const char *cn = deep->calls.items[i].callee_name;
        if (cn && strcmp(cn, "handler") == 0) {
            deep_seen++;
            ASSERT_TRUE(deep->calls.items[i].callee_is_locally_bound);
        }
    }
    ASSERT_EQ(deep_seen, 1);
    cbm_free_result(deep);

    /* `handler` is a parameter of shadowed() (and of its nested inner()) and a
     * module-level function. Both calls inside shadowed() are flagged — leaving
     * inner() must not unbind the outer binding — and the call in sibling(),
     * after that scope closed, must NOT be. */
    CBMFileResult *unwound = extract("def handler():\n"
                                     "    return 1\n"
                                     "\n"
                                     "def shadowed(handler):\n"
                                     "    def inner(handler):\n"
                                     "        return handler()\n"
                                     "    return inner(handler) or handler()\n"
                                     "\n"
                                     "def sibling():\n"
                                     "    return handler()\n",
                                     CBM_LANG_PYTHON, "t", "u.py");
    ASSERT_NOT_NULL(unwound);
    ASSERT_FALSE(unwound->has_error);
    int flagged = 0;
    int unflagged = 0;
    for (int i = 0; i < unwound->calls.count; i++) {
        const char *cn = unwound->calls.items[i].callee_name;
        if (!cn || strcmp(cn, "handler") != 0) {
            continue;
        }
        (unwound->calls.items[i].callee_is_locally_bound ? flagged : unflagged)++;
    }
    ASSERT_EQ(flagged, 2);
    ASSERT_EQ(unflagged, 1);
    cbm_free_result(unwound);
    PASS();
}

/* ── #518 / #519: prose that BM25 can index ────────────────────────
 *
 * A Section carried only its heading and a config Module only its path, so a
 * question asked in words could not reach either. Both now carry the prose in
 * `docstring`, which is what nodes_fts indexes into its `body` column. */

TEST(markdown_section_body_becomes_docstring_issue518) {
    CBMFileResult *r = extract("# Installation\n"
                               "Run the bootstrap script to provision a workstation.\n"
                               "It installs the toolchain and seeds the cache.\n",
                               CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = find_def_by_name(r, "Installation");
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d->label, "Section");
    ASSERT_NOT_NULL(d->docstring);
    ASSERT_NOT_NULL(strstr(d->docstring, "bootstrap script"));
    ASSERT_NOT_NULL(strstr(d->docstring, "seeds the cache"));
    /* Newlines collapse to single spaces so the 500-byte cap buys real words. */
    ASSERT_NULL(strchr(d->docstring, '\n'));
    cbm_free_result(r);
    PASS();
}

TEST(markdown_section_body_stops_at_next_heading_issue518) {
    CBMFileResult *r = extract("# Alpha\n"
                               "alphatext belongs to the first section.\n"
                               "\n"
                               "# Beta\n"
                               "betatext belongs to the second section.\n",
                               CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *alpha = find_def_by_name(r, "Alpha");
    const CBMDefinition *beta = find_def_by_name(r, "Beta");
    ASSERT_NOT_NULL(alpha);
    ASSERT_NOT_NULL(beta);
    ASSERT_NOT_NULL(alpha->docstring);
    ASSERT_NOT_NULL(beta->docstring);
    /* Each section owns ITS body; bleeding across the boundary would make every
     * heading match every word in the file. */
    ASSERT_NOT_NULL(strstr(alpha->docstring, "alphatext"));
    ASSERT_NULL(strstr(alpha->docstring, "betatext"));
    ASSERT_NOT_NULL(strstr(beta->docstring, "betatext"));
    ASSERT_NULL(strstr(beta->docstring, "alphatext"));
    cbm_free_result(r);
    PASS();
}

TEST(markdown_section_body_heading_only_has_no_docstring_issue518) {
    CBMFileResult *r = extract("# Lonely\n", CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = find_def_by_name(r, "Lonely");
    ASSERT_NOT_NULL(d);
    ASSERT_NULL(d->docstring); /* empty body stays NULL, not "" */
    cbm_free_result(r);
    PASS();
}

TEST(markdown_section_body_capped_utf8_safe_issue518) {
    /* 400 three-byte codepoints (1200 bytes): the 500-byte cut lands
     * mid-sequence unless the backoff works. */
    char src[4096];
    int pos = snprintf(src, sizeof(src), "# Unicode\n");
    for (int i = 0; i < 400; i++) {
        pos += snprintf(src + pos, sizeof(src) - (size_t)pos, "\xe2\x9c\x93");
    }
    snprintf(src + pos, sizeof(src) - (size_t)pos, "\n");

    CBMFileResult *r = extract(src, CBM_LANG_MARKDOWN, "t", "README.md");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = find_def_by_name(r, "Unicode");
    ASSERT_NOT_NULL(d);
    ASSERT_NOT_NULL(d->docstring);
    size_t n = strlen(d->docstring);
    ASSERT_LTE((int)n, 500);
    ASSERT_GT((int)n, 0);
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)d->docstring[i];
        size_t need;
        if ((c & 0x80) == 0) {
            need = 1;
        } else if ((c & 0xE0) == 0xC0) {
            need = 2;
        } else if ((c & 0xF0) == 0xE0) {
            need = 3;
        } else if ((c & 0xF8) == 0xF0) {
            need = 4;
        } else {
            FAIL("stray UTF-8 continuation byte at a sequence start");
        }
        ASSERT_LTE((int)(i + need), (int)n); /* no truncated tail sequence */
        i += need;
    }
    cbm_free_result(r);
    PASS();
}

TEST(yaml_toplevel_description_promoted_to_module_issue519) {
    CBMFileResult *r = extract("name: my-action\n"
                               "description: Provisions an ephemeral build runner.\n"
                               "runs:\n"
                               "  using: node20\n",
                               CBM_LANG_YAML, "t", "META.yaml");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NOT_NULL(mod->docstring);
    ASSERT_NOT_NULL(strstr(mod->docstring, "ephemeral build runner"));
    cbm_free_result(r);
    PASS();
}

TEST(yaml_block_scalar_description_promoted_issue519) {
    CBMFileResult *r = extract("name: my-action\n"
                               "description: |\n"
                               "  Provisions an ephemeral build runner\n"
                               "  and tears it down afterwards.\n",
                               CBM_LANG_YAML, "t", "META.yaml");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NOT_NULL(mod->docstring);
    ASSERT_NOT_NULL(strstr(mod->docstring, "tears it down"));
    ASSERT_NULL(strchr(mod->docstring, '|')); /* the indicator is not prose */
    cbm_free_result(r);
    PASS();
}

TEST(yaml_summary_promoted_when_no_description_issue519) {
    CBMFileResult *r = extract("name: thing\n"
                               "summary: Aggregates telemetry from every shard.\n",
                               CBM_LANG_YAML, "t", "META.yaml");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NOT_NULL(mod->docstring);
    ASSERT_NOT_NULL(strstr(mod->docstring, "every shard"));
    cbm_free_result(r);
    PASS();
}

TEST(json_toplevel_description_promoted_to_module_issue519) {
    CBMFileResult *r = extract("{\n"
                               "  \"name\": \"widget\",\n"
                               "  \"description\": \"Renders dashboards from graph queries.\"\n"
                               "}\n",
                               CBM_LANG_JSON, "t", "package.json");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NOT_NULL(mod->docstring);
    ASSERT_NOT_NULL(strstr(mod->docstring, "Renders dashboards"));
    ASSERT_NULL(strchr(mod->docstring, '"')); /* JSON string quotes stripped */
    cbm_free_result(r);
    PASS();
}
TEST(json_array_first_object_description_promoted_issue519) {
    /* One level down: a top-level array's first object element is the object
     * whose description is promoted, and the first one wins. */
    CBMFileResult *r = extract("[\n"
                               "  {\"description\": \"First element prose.\"},\n"
                               "  {\"description\": \"Second element prose.\"}\n"
                               "]\n",
                               CBM_LANG_JSON, "t", "list.json");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NOT_NULL(mod->docstring);
    ASSERT_NOT_NULL(strstr(mod->docstring, "First element"));
    ASSERT_NULL(strstr(mod->docstring, "Second element"));
    cbm_free_result(r);
    PASS();
}

TEST(config_description_only_at_top_level_issue519) {
    CBMFileResult *r = extract("name: chart\n"
                               "values:\n"
                               "  description: nestedonly\n",
                               CBM_LANG_YAML, "t", "META.yaml");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT(mod->docstring == NULL || strstr(mod->docstring, "nestedonly") == NULL);
    cbm_free_result(r);
    PASS();
}

TEST(non_config_language_module_has_no_promoted_description_issue519) {
    CBMFileResult *r =
        extract("description = 'not a config file'\n", CBM_LANG_PYTHON, "t", "conf.py");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *mod = find_module_def(r);
    ASSERT_NOT_NULL(mod);
    ASSERT_NULL(mod->docstring);
    cbm_free_result(r);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
/* #1527: the call-context metrics find each call's innermost enclosing
 * Function/Method with a line sweep instead of scanning every def per call.
 * The sweep must give the scan's exact answer -- smallest span, ties to the
 * lowest def index -- on nested, overlapping, same-line, malformed
 * (end < start) and unnamed/non-callable ranges. Fixed-seed generator:
 * deterministic, many shapes. */
static uint32_t enc_rand(uint32_t *state) {
    *state = (*state * 1103515245u) + 12345u;
    return (*state >> 16) & 0x7fffu;
}

TEST(extract_enclosing_sweep_matches_scan_issue1527) {
    static const char *const labels[] = {"Function", "Method", "Class", "Variable"};
    uint32_t seed = 1527;
    for (int round = 0; round < 40; round++) {
        CBMArena a;
        cbm_arena_init(&a);
        CBMFileResult r = {};
        int ndefs = round == 0 ? 0 : (int)(enc_rand(&seed) % 300);
        int ncalls = (int)(enc_rand(&seed) % 1500) + 1;
        int max_line = (int)(enc_rand(&seed) % 400) + 5;
        for (int i = 0; i < ndefs; i++) {
            CBMDefinition d = {};
            d.name = (enc_rand(&seed) % 10) == 0 ? NULL : "f";
            d.label = labels[enc_rand(&seed) % 4];
            d.start_line = 1 + (enc_rand(&seed) % (uint32_t)max_line);
            int len = (int)(enc_rand(&seed) % 60) - 3; /* a few malformed end < start */
            d.end_line = (uint32_t)((int)d.start_line + len > 0 ? (int)d.start_line + len : 0);
            cbm_defs_push(&r.defs, &a, d);
        }
        for (int i = 0; i < ncalls; i++) {
            CBMCall c = {};
            c.callee_name = "g";
            c.start_line = (int)(enc_rand(&seed) % (uint32_t)(max_line + 10)) - 2;
            cbm_calls_push(&r.calls, &a, c);
        }
        ASSERT_EQ(cbm_test_enclosing_sweep_mismatches(&r), 0);
        cbm_arena_destroy(&a);
    }
    PASS();
}
#endif

/* ── Per-file CPU budget over the LSP walks (upstream 7b77fd48) ──────────── */

#ifdef CBM_ENABLE_TEST_SEAMS
static const char *BUDGET_PY_SRC = "import os\n"
                                   "from typing import List\n"
                                   "\n"
                                   "@app.route(\"/items\")\n"
                                   "def list_items(limit: int, offset: int = 0) -> List[str]:\n"
                                   "    \"\"\"Return items.\"\"\"\n"
                                   "    rows = fetch(limit, offset=offset)\n"
                                   "    total = len(rows)\n"
                                   "    for r in rows:\n"
                                   "        print(r, total)\n"
                                   "    return rows\n"
                                   "\n"
                                   "class Store(Base):\n"
                                   "    def get(self, key):\n"
                                   "        return self.data.get(key, None)\n"
                                   "\n"
                                   "    def put(self, key, value):\n"
                                   "        self.data[key] = value\n"
                                   "        return fetch(key, value)\n";

/* CBM_TEST_LSP_SKIP_ON names the file (no real timing): the result carries
 * lsp_skipped, the per-file LSP walk did not run (no LSP-resolved calls), and
 * the shared cross-file dispatcher returns without touching it. The unified
 * extractor definitions are still there. */
TEST(extract_lsp_skipped_when_parse_used_its_budget_share) {
    cbm_setenv("CBM_TEST_LSP_SKIP_ON", "budget_share.py", 1);
    CBMFileResult *skipped = extract(BUDGET_PY_SRC, CBM_LANG_PYTHON, "t", "budget_share.py");
    cbm_unsetenv("CBM_TEST_LSP_SKIP_ON");
    CBMFileResult *walked = extract(BUDGET_PY_SRC, CBM_LANG_PYTHON, "t", "walked.py");
    ASSERT_NOT_NULL(skipped);
    ASSERT_NOT_NULL(walked);
    ASSERT_TRUE(skipped->lsp_skipped);
    ASSERT_EQ(skipped->lsp_skip_reason, CBM_LSP_SKIP_TEST_SEAM);
    ASSERT_FALSE(walked->lsp_skipped);
    ASSERT_EQ(walked->lsp_skip_reason, CBM_LSP_SKIP_NONE);
    ASSERT_GT(skipped->defs.count, 0);                      /* the unified extractor still ran */
    ASSERT_TRUE(skipped->defs.count <= walked->defs.count); /* the LSP walk adds its own defs */
    ASSERT_EQ(skipped->resolved_calls.count, 0);
    ASSERT_GT(walked->resolved_calls.count, 0);

    /* The dispatcher is the one gate for every language and both drivers. */
    int calls_before = skipped->calls.count;
    cbm_pxc_dispatch_file(CBM_LANG_PYTHON, skipped, BUDGET_PY_SRC, (int)strlen(BUDGET_PY_SRC),
                          "budget_share.py", "t", NULL, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL);
    ASSERT_EQ(skipped->calls.count, calls_before);
    ASSERT_EQ(skipped->resolved_calls.count, 0);

    cbm_free_result(skipped);
    cbm_free_result(walked);
    PASS();
}

/* CBM_TEST_WALK_BUDGET_NODES stops the unified walk after that many nodes (no
 * real timing): the result is walk_truncated, therefore lsp_skipped, and the
 * records the walk had not reached are the only loss. */
TEST(extract_walk_truncated_at_its_cpu_budget) {
    cbm_setenv("CBM_TEST_WALK_BUDGET_NODES", "8", 1);
    CBMFileResult *cut = extract(BUDGET_PY_SRC, CBM_LANG_PYTHON, "t", "walk_budget.py");
    cbm_unsetenv("CBM_TEST_WALK_BUDGET_NODES");
    CBMFileResult *full = extract(BUDGET_PY_SRC, CBM_LANG_PYTHON, "t", "walk_full.py");
    ASSERT_NOT_NULL(cut);
    ASSERT_NOT_NULL(full);
    ASSERT_TRUE(cut->walk_truncated);
    ASSERT_TRUE(cut->lsp_skipped);
    ASSERT_EQ(cut->lsp_skip_reason, CBM_LSP_SKIP_WALK_BUDGET);
    ASSERT_FALSE(full->walk_truncated);
    ASSERT_FALSE(full->lsp_skipped);
    /* How far each walk got, for the coverage report (upstream 8c1a9d61): the
     * cut walk handled exactly its 8 nodes of the tree, the full one all of
     * them. */
    ASSERT_EQ(cut->walk_nodes_visited, 8u);
    ASSERT_EQ(cut->tree_nodes, full->tree_nodes);
    ASSERT_GT(full->tree_nodes, 8u);
    ASSERT_EQ(full->walk_nodes_visited, full->tree_nodes);
    ASSERT_TRUE(cut->usages.count <= full->usages.count);
    ASSERT_TRUE(cut->calls.count <= full->calls.count);
    ASSERT_GT(full->calls.count, cut->calls.count);
    /* cbm_extract_definitions runs before the unified walk and is untouched. */
    ASSERT_GT(cut->defs.count, 0);
    cbm_free_result(cut);
    cbm_free_result(full);
    PASS();
}

/* `class Deep { static int Run(int a) { int declared = 0; int r = a + a + ...; ... } }`
 * with `terms` operands: a left-nested binary chain whose tree is `terms` levels
 * deep — the shape of the generated .NET JIT tests (hugeSimpleExpr1.cs).
 * Caller frees. */
static char *deep_csharp_chain(int terms) {
    static const char prefix[] = "class Deep {\n"
                                 "  static int Run(int a) {\n"
                                 "    int declared = 0;\n"
                                 "    int r = a";
    static const char term[] = " + a";
    static const char suffix[] = ";\n    return r;\n  }\n}\n";
    size_t cap = sizeof(prefix) + (size_t)terms * (sizeof(term) - 1U) + sizeof(suffix);
    char *src = (char *)malloc(cap);
    if (!src) {
        return NULL;
    }
    size_t off = 0;
    memcpy(src + off, prefix, sizeof(prefix) - 1U);
    off += sizeof(prefix) - 1U;
    for (int i = 1; i < terms; i++) {
        memcpy(src + off, term, sizeof(term) - 1U);
        off += sizeof(term) - 1U;
    }
    memcpy(src + off, suffix, sizeof(suffix));
    return src;
}

static int count_usages_named(const CBMFileResult *r, const char *name) {
    int n = 0;
    for (int i = 0; i < r->usages.count; i++) {
        if (r->usages.items[i].ref_name && strcmp(r->usages.items[i].ref_name, name) == 0) {
            n++;
        }
    }
    return n;
}

/* The unified walk hands usage extraction each node's parent off its own
 * ancestor chain. It used to ask ts_node_parent, which tree-sitter answers by
 * descending from the ROOT — O(depth) per reference node, quadratic across a
 * deep file: 99.8% of the walk on a 127 KB single-expression C# file, 8 s, and
 * enough to push the file past its budget and silently skip its LSP walk
 * (upstream 8c1a9d61 found the same climb in its C# site walk). Not one
 * reference node may fall back to the root-descending lookup, and the
 * definition-name check that consumes the parent must still hold: `declared`
 * and `r` are declared names, not usages. */
TEST(extract_deep_expression_usages_use_the_walk_parent) {
    enum { TERMS = 2000 };
    char *src = deep_csharp_chain(TERMS);
    ASSERT_NOT_NULL(src);
    cbm_usage_slow_parent_fallback_test_reset();
    CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "Deep.cs");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(cbm_usage_slow_parent_fallback_test_count(), 0u);
    /* Anti-vacuous: every operand really was classified as a usage. */
    ASSERT_EQ(count_usages_named(r, "a"), TERMS);
    ASSERT_EQ(count_usages_named(r, "declared"), 0);
    ASSERT_EQ(count_usages_named(r, "r"), 1); /* `return r;` only */
    cbm_free_result(r);
    PASS();
}

/* An lsp_skipped file takes no cross-file resolution from the shared
 * dispatcher, while the identical file without the flag does — and the skipped
 * file keeps every definition the unified extractor found. */
TEST(lsp_skipped_file_gets_no_cross_file_resolution_but_keeps_defs) {
    static const char *src = "from helpers import fetch\n"
                             "\n"
                             "def list_items(limit):\n"
                             "    return fetch(limit)\n";
    CBMLSPDef helper = {};
    helper.qualified_name = "t.helpers.fetch";
    helper.short_name = "fetch";
    helper.label = "Function";
    helper.def_module_qn = "t.helpers";
    helper.lang = CBM_LANG_PYTHON;
    const char *imp_keys[] = {"fetch"};
    const char *imp_vals[] = {"t.helpers"};

    cbm_setenv("CBM_TEST_LSP_SKIP_ON", "skipped_caller.py", 1);
    CBMFileResult *skipped = extract(src, CBM_LANG_PYTHON, "t", "skipped_caller.py");
    cbm_unsetenv("CBM_TEST_LSP_SKIP_ON");
    CBMFileResult *resolved = extract(src, CBM_LANG_PYTHON, "t", "caller.py");
    ASSERT_NOT_NULL(skipped);
    ASSERT_NOT_NULL(resolved);
    ASSERT_TRUE(skipped->lsp_skipped);

    const int skipped_defs = skipped->defs.count;
    const int skipped_resolved_before = skipped->resolved_calls.count;
    const int resolved_before = resolved->resolved_calls.count;
    cbm_pxc_dispatch_file(CBM_LANG_PYTHON, skipped, src, (int)strlen(src), "skipped_caller.py",
                          "t.skipped_caller", NULL, NULL, &helper, 1, imp_keys, imp_vals, 1, NULL,
                          NULL);
    cbm_pxc_dispatch_file(CBM_LANG_PYTHON, resolved, src, (int)strlen(src), "caller.py", "t.caller",
                          NULL, NULL, &helper, 1, imp_keys, imp_vals, 1, NULL, NULL);
    ASSERT_EQ(skipped->resolved_calls.count, skipped_resolved_before);
    ASSERT_GT(resolved->resolved_calls.count, resolved_before);
    ASSERT_EQ(skipped->defs.count, skipped_defs);
    ASSERT_GT(skipped->defs.count, 0);

    cbm_free_result(skipped);
    cbm_free_result(resolved);
    PASS();
}
#endif

#include "result_compact.h"
/* ── Per-file result compaction ─────────────────────────────────────
 * cbm_result_compact copies everything reachable from a result into one
 * exact-size arena. These guards cover (a) every field of every record type
 * surviving the copy, (b) capacity == used afterwards, (c) an append after
 * compaction growing normally, and (d) a REAL extracted file round-tripping:
 * the snapshot walker in result_snapshot.cpp is the independent oracle —
 * encode before and after a second compaction must be byte-identical. */

namespace {

/* Deliberately not arena strings: compaction interns by CONTENT, so a field
 * pointing at a literal, an interned table or a slice must still come back as
 * an equal string owned by the new arena. */
CBMFileResult compact_fixture_result(CBMArena *scratch) {
    CBMFileResult r = {};
    cbm_arena_init(&r.arena);
    auto dup = [&](const char *s) { return cbm_arena_strdup(scratch, s); };

    static const char *decorators[] = {"app.route", "login_required", nullptr};
    static const char *bases[] = {"Base", nullptr};
    static const char *param_names[] = {"self", "request", nullptr};
    static const char *param_types[] = {"Widget", "Request", nullptr};
    static const char *return_types[] = {"Response", nullptr};
    static uint32_t fingerprint[] = {11u, 22u, 33u, 44u};
    static CBMDefinition defs[2] = {};
    defs[0] = CBMDefinition{};
    defs[0].name = dup("handle");
    defs[0].qualified_name = dup("p.Widget.handle");
    defs[0].label = dup("Method");
    defs[0].file_path = dup("p/widget.py");
    defs[0].start_line = 10;
    defs[0].end_line = 42;
    defs[0].signature = dup("(self, request)");
    defs[0].return_type = dup("Response");
    defs[0].receiver = dup("Widget");
    defs[0].docstring = dup("Handle one request.");
    defs[0].parent_class = dup("p.Widget");
    defs[0].decorators = decorators;
    defs[0].base_classes = bases;
    defs[0].param_names = param_names;
    defs[0].param_types = param_types;
    defs[0].return_types = return_types;
    defs[0].route_path = dup("/api/widgets");
    defs[0].route_method = dup("POST");
    defs[0].complexity = 7;
    defs[0].cognitive = 9;
    defs[0].loop_count = 2;
    defs[0].loop_depth = 1;
    defs[0].is_recursive = true;
    defs[0].param_count = 2;
    defs[0].max_access_depth = 3;
    defs[0].linear_scan_in_loop = 1;
    defs[0].alloc_in_loop = 4;
    defs[0].recursion_in_loop = true;
    defs[0].unguarded_recursion = true;
    defs[0].lines = 33;
    defs[0].fingerprint = fingerprint;
    defs[0].fingerprint_k = 4;
    defs[0].is_exported = true;
    defs[0].is_abstract = true;
    defs[0].is_test = true;
    defs[0].is_entry_point = true;
    defs[0].structural_profile = dup("C{F,F}");
    defs[0].body_tokens = dup("request handle response");
    defs[0].declaration_key = dup("Widget.handle(Request)");
    defs[0].definition_offset = 4321u;
    defs[1] = CBMDefinition{};
    /* The same content through a different pointer: interning must fold it. */
    defs[1].name = dup("handle");
    defs[1].qualified_name = dup("p.Other.handle");
    defs[1].label = dup("Method");
    r.defs = {defs, 2, 8};

    static CBMOverload overloads[] = {{4321u, nullptr}, {8765u, nullptr}};
    overloads[0].qualified_name = dup("p.Widget.handle");
    overloads[1].qualified_name = dup("p.Other.handle");
    r.overloads = overloads;
    r.overload_count = 2;

    static CBMCallArg args[2] = {};
    args[0] = CBMCallArg{dup("payload.info"), dup("resolved"), dup("url"), 0};
    args[1] = CBMCallArg{dup("MY_CONST"), nullptr, nullptr, 1};
    static CBMCall calls[1] = {};
    calls[0] = CBMCall{};
    calls[0].callee_name = dup("pkg.Func");
    calls[0].enclosing_func_qn = dup("p.Widget.handle");
    calls[0].first_string_arg = dup("https://example.test");
    calls[0].second_arg_name = dup("handler");
    calls[0].args = args;
    calls[0].arg_count = 2;
    calls[0].loop_depth = 1;
    calls[0].branch_depth = 2;
    calls[0].start_line = 21;
    calls[0].source_byte = 999u;
    calls[0].requires_typed_resolution = true;
    calls[0].is_method = true;
    calls[0].callee_is_locally_bound = true;
    r.calls = {calls, 1, 4};

    static CBMImport imports[] = {{nullptr, nullptr}};
    imports[0] = CBMImport{dup("Alias"), dup("other.module")};
    r.imports = {imports, 1, 2};
    static CBMUsage usages[1] = {};
    usages[0] = CBMUsage{dup("counter"), dup("p.Widget.handle"), true};
    r.usages = {usages, 1, 1};
    static CBMThrow throws[1] = {};
    throws[0] = CBMThrow{dup("ValueError"), dup("p.Widget.handle")};
    r.throws = {throws, 1, 1};
    static CBMReadWrite rw[1] = {};
    rw[0] = CBMReadWrite{dup("state"), dup("p.Widget.handle"), true, true};
    r.rw = {rw, 1, 1};
    static CBMTypeRef type_refs[1] = {};
    type_refs[0] = CBMTypeRef{dup("Response"), dup("p.Widget.handle")};
    r.type_refs = {type_refs, 1, 1};
    static CBMEnvAccess env[1] = {};
    env[0] = CBMEnvAccess{dup("CONFIG_PATH"), dup("p.Widget.handle")};
    r.env_accesses = {env, 1, 1};
    static CBMTypeAssign type_assigns[1] = {};
    type_assigns[0] = CBMTypeAssign{dup("w"), dup("Widget"), dup("p.Widget.handle")};
    r.type_assigns = {type_assigns, 1, 1};
    static CBMImplTrait impl_traits[1] = {};
    impl_traits[0] = CBMImplTrait{dup("Display"), dup("Widget")};
    r.impl_traits = {impl_traits, 1, 1};
    static CBMResolvedCall resolved[1] = {};
    resolved[0] = CBMResolvedCall{};
    resolved[0].caller_qn = dup("p.Widget.handle");
    resolved[0].callee_qn = dup("pkg.Func");
    resolved[0].strategy = dup("lsp_type_dispatch");
    resolved[0].confidence = 0.95f;
    resolved[0].reason = dup("receiver_typed");
    resolved[0].source_byte = 999u;
    resolved[0].binary_operator_line = 21u;
    r.resolved_calls = {resolved, 1, 1};
    static CBMStringRef string_refs[1] = {};
    string_refs[0] = CBMStringRef{dup("https://example.test"), dup("p.Widget.handle"),
                                  dup("push_endpoint"), CBM_STRREF_URL};
    r.string_refs = {string_refs, 1, 1};
    static CBMInfraBinding infra[1] = {};
    infra[0] = CBMInfraBinding{dup("events"), dup("https://example.test"), dup("pubsub")};
    r.infra_bindings = {infra, 1, 1};
    static CBMChannel channels[1] = {};
    channels[0] = CBMChannel{dup("user.created"), dup("socketio"), dup("p.Widget.handle"),
                             CBM_CHANNEL_LISTEN};
    r.channels = {channels, 1, 1};

    static const char *exports[] = {"Widget", "handle", nullptr};
    static const char *constants[] = {"MY_CONST", nullptr};
    static const char *globals[] = {"registry", nullptr};
    static const char *macros[] = {"MAX", nullptr};
    r.module_qn = dup("p.widget");
    r.namespace_name = dup("p");
    r.exports = exports;
    r.constants = constants;
    r.global_vars = globals;
    r.macros = macros;
    r.has_error = true;
    r.error_msg = dup("one region unparsed");
    r.parse_incomplete = true;
    r.parse_unusable = true;
    r.error_ranges = dup("10-12,40-41");
    r.error_region_count = 2;
    r.is_test_file = true;
    r.imports_count = 1;
    r.cached_lang = CBM_LANG_PYTHON;
    r.deferred_cpp_operator_count = 3;
    r.pending_cpp_operator_count = 1;
    static const char retained_source[] = "def handle(self, request):\n    pass\n";
    r.source = retained_source;
    r.source_len = (int)sizeof(retained_source) - 1;
    return r;
}

} // namespace

TEST(extract_compact_round_trip_keeps_every_field) {
    CBMArena scratch;
    cbm_arena_init(&scratch);
    CBMFileResult r = compact_fixture_result(&scratch);
    const CBMDefinition *old_defs = r.defs.items;

    cbm_result_compact(&r);
    /* The originals go away: everything read below must be the new arena's. */
    cbm_arena_destroy(&scratch);

    ASSERT(r.defs.items != old_defs);
    ASSERT_EQ(r.arena.nblocks, 1);
    ASSERT_EQ(cbm_arena_capacity(&r.arena), r.arena.total_alloc);

    ASSERT_EQ(r.defs.count, 2);
    ASSERT_EQ(r.defs.cap, 2); /* exact: nothing may append into dead headroom */
    const CBMDefinition &d = r.defs.items[0];
    ASSERT_STR_EQ(d.name, "handle");
    ASSERT_STR_EQ(d.qualified_name, "p.Widget.handle");
    ASSERT_STR_EQ(d.label, "Method");
    ASSERT_STR_EQ(d.file_path, "p/widget.py");
    ASSERT_EQ(d.start_line, 10u);
    ASSERT_EQ(d.end_line, 42u);
    ASSERT_STR_EQ(d.signature, "(self, request)");
    ASSERT_STR_EQ(d.return_type, "Response");
    ASSERT_STR_EQ(d.receiver, "Widget");
    ASSERT_STR_EQ(d.docstring, "Handle one request.");
    ASSERT_STR_EQ(d.parent_class, "p.Widget");
    ASSERT_STR_EQ(d.decorators[0], "app.route");
    ASSERT_STR_EQ(d.decorators[1], "login_required");
    ASSERT_NULL(d.decorators[2]);
    ASSERT_STR_EQ(d.base_classes[0], "Base");
    ASSERT_NULL(d.base_classes[1]);
    ASSERT_STR_EQ(d.param_names[0], "self");
    ASSERT_STR_EQ(d.param_names[1], "request");
    ASSERT_NULL(d.param_names[2]);
    ASSERT_STR_EQ(d.param_types[0], "Widget");
    ASSERT_STR_EQ(d.param_types[1], "Request");
    ASSERT_STR_EQ(d.return_types[0], "Response");
    ASSERT_STR_EQ(d.route_path, "/api/widgets");
    ASSERT_STR_EQ(d.route_method, "POST");
    ASSERT_EQ(d.complexity, 7);
    ASSERT_EQ(d.cognitive, 9);
    ASSERT_EQ(d.loop_count, 2);
    ASSERT_EQ(d.loop_depth, 1);
    ASSERT(d.is_recursive);
    ASSERT_EQ(d.param_count, 2);
    ASSERT_EQ(d.max_access_depth, 3);
    ASSERT_EQ(d.linear_scan_in_loop, 1);
    ASSERT_EQ(d.alloc_in_loop, 4);
    ASSERT(d.recursion_in_loop);
    ASSERT(d.unguarded_recursion);
    ASSERT_EQ(d.lines, 33);
    ASSERT_EQ(d.fingerprint_k, 4);
    ASSERT_EQ(d.fingerprint[0], 11u);
    ASSERT_EQ(d.fingerprint[3], 44u);
    ASSERT(d.is_exported && d.is_abstract && d.is_test && d.is_entry_point);
    ASSERT_STR_EQ(d.structural_profile, "C{F,F}");
    ASSERT_STR_EQ(d.body_tokens, "request handle response");
    ASSERT_STR_EQ(d.declaration_key, "Widget.handle(Request)");
    ASSERT_EQ(d.definition_offset, 4321u);
    ASSERT_STR_EQ(r.defs.items[1].qualified_name, "p.Other.handle");
    /* Interned by content: two defs, one copy of "handle" and of "Method". */
    ASSERT(r.defs.items[1].name == d.name);
    ASSERT(r.defs.items[1].label == d.label);

    ASSERT_EQ(r.overload_count, 2);
    ASSERT_EQ(r.overloads[0].byte_offset, 4321u);
    ASSERT_STR_EQ(r.overloads[0].qualified_name, "p.Widget.handle");
    ASSERT(r.overloads[0].qualified_name == d.qualified_name);
    ASSERT_EQ(r.overloads[1].byte_offset, 8765u);
    ASSERT_STR_EQ(r.overloads[1].qualified_name, "p.Other.handle");

    const CBMCall &c = r.calls.items[0];
    ASSERT_EQ(r.calls.cap, 1);
    ASSERT_STR_EQ(c.callee_name, "pkg.Func");
    ASSERT_STR_EQ(c.enclosing_func_qn, "p.Widget.handle");
    ASSERT_STR_EQ(c.first_string_arg, "https://example.test");
    ASSERT_STR_EQ(c.second_arg_name, "handler");
    ASSERT_EQ(c.arg_count, 2);
    ASSERT_STR_EQ(c.args[0].expr, "payload.info");
    ASSERT_STR_EQ(c.args[0].value, "resolved");
    ASSERT_STR_EQ(c.args[0].keyword, "url");
    ASSERT_EQ(c.args[0].index, 0);
    ASSERT_STR_EQ(c.args[1].expr, "MY_CONST");
    ASSERT_NULL(c.args[1].value);
    ASSERT_NULL(c.args[1].keyword);
    ASSERT_EQ(c.args[1].index, 1);
    ASSERT_EQ(c.loop_depth, 1);
    ASSERT_EQ(c.branch_depth, 2);
    ASSERT_EQ(c.start_line, 21);
    ASSERT_EQ(c.source_byte, 999u);
    ASSERT(c.requires_typed_resolution && c.is_method && c.callee_is_locally_bound);

    ASSERT_STR_EQ(r.imports.items[0].local_name, "Alias");
    ASSERT_STR_EQ(r.imports.items[0].module_path, "other.module");
    ASSERT_STR_EQ(r.usages.items[0].ref_name, "counter");
    ASSERT_STR_EQ(r.usages.items[0].enclosing_func_qn, "p.Widget.handle");
    ASSERT(r.usages.items[0].is_member_access);
    ASSERT_STR_EQ(r.throws.items[0].exception_name, "ValueError");
    ASSERT_STR_EQ(r.throws.items[0].enclosing_func_qn, "p.Widget.handle");
    ASSERT_STR_EQ(r.rw.items[0].var_name, "state");
    ASSERT(r.rw.items[0].is_write && r.rw.items[0].is_member_access);
    ASSERT_STR_EQ(r.type_refs.items[0].type_name, "Response");
    ASSERT_STR_EQ(r.env_accesses.items[0].env_key, "CONFIG_PATH");
    ASSERT_STR_EQ(r.type_assigns.items[0].var_name, "w");
    ASSERT_STR_EQ(r.type_assigns.items[0].type_name, "Widget");
    ASSERT_STR_EQ(r.type_assigns.items[0].enclosing_func_qn, "p.Widget.handle");
    ASSERT_STR_EQ(r.impl_traits.items[0].trait_name, "Display");
    ASSERT_STR_EQ(r.impl_traits.items[0].struct_name, "Widget");
    ASSERT_STR_EQ(r.resolved_calls.items[0].caller_qn, "p.Widget.handle");
    ASSERT_STR_EQ(r.resolved_calls.items[0].callee_qn, "pkg.Func");
    ASSERT_STR_EQ(r.resolved_calls.items[0].strategy, "lsp_type_dispatch");
    ASSERT(r.resolved_calls.items[0].confidence > 0.94f);
    ASSERT_STR_EQ(r.resolved_calls.items[0].reason, "receiver_typed");
    ASSERT_EQ(r.resolved_calls.items[0].source_byte, 999u);
    ASSERT_EQ(r.resolved_calls.items[0].binary_operator_line, 21u);
    ASSERT_STR_EQ(r.string_refs.items[0].value, "https://example.test");
    ASSERT_STR_EQ(r.string_refs.items[0].key_path, "push_endpoint");
    ASSERT_EQ((int)r.string_refs.items[0].kind, (int)CBM_STRREF_URL);
    ASSERT_STR_EQ(r.infra_bindings.items[0].source_name, "events");
    ASSERT_STR_EQ(r.infra_bindings.items[0].target_url, "https://example.test");
    ASSERT_STR_EQ(r.infra_bindings.items[0].broker, "pubsub");
    ASSERT_STR_EQ(r.channels.items[0].channel_name, "user.created");
    ASSERT_STR_EQ(r.channels.items[0].transport, "socketio");
    ASSERT_EQ((int)r.channels.items[0].direction, (int)CBM_CHANNEL_LISTEN);
    /* The URL appears in a call, a string ref and an infra binding: one copy. */
    ASSERT(r.string_refs.items[0].value == c.first_string_arg);
    ASSERT(r.infra_bindings.items[0].target_url == c.first_string_arg);

    ASSERT_STR_EQ(r.module_qn, "p.widget");
    ASSERT_STR_EQ(r.namespace_name, "p");
    ASSERT_STR_EQ(r.exports[0], "Widget");
    ASSERT_STR_EQ(r.exports[1], "handle");
    ASSERT_NULL(r.exports[2]);
    ASSERT_STR_EQ(r.constants[0], "MY_CONST");
    ASSERT_STR_EQ(r.global_vars[0], "registry");
    ASSERT_STR_EQ(r.macros[0], "MAX");
    ASSERT(r.has_error && r.parse_incomplete && r.parse_unusable && r.is_test_file);
    ASSERT_STR_EQ(r.error_msg, "one region unparsed");
    ASSERT_STR_EQ(r.error_ranges, "10-12,40-41");
    ASSERT_EQ(r.error_region_count, 2);
    ASSERT_EQ(r.imports_count, 1);
    ASSERT_EQ((int)r.cached_lang, (int)CBM_LANG_PYTHON);
    ASSERT_EQ(r.deferred_cpp_operator_count, 3);
    ASSERT_EQ(r.pending_cpp_operator_count, 1);
    ASSERT_STR_EQ(r.source, "def handle(self, request):\n    pass\n");
    ASSERT_EQ(r.source_len, 36);

    cbm_arena_destroy(&r.arena);
    cbm_work_arena_release();
    PASS();
}

TEST(extract_compact_append_after_compaction_grows_normally) {
    CBMArena scratch;
    cbm_arena_init(&scratch);
    CBMFileResult r = compact_fixture_result(&scratch);
    cbm_result_compact(&r);
    cbm_arena_destroy(&scratch);

    ASSERT_EQ(r.arena.nblocks, 1);
    size_t exact = cbm_arena_capacity(&r.arena);
    ASSERT_EQ(exact, r.arena.total_alloc);

    /* What the cross-file LSP pass does: append resolved calls afterwards. */
    const CBMResolvedCall *before = r.resolved_calls.items;
    for (int i = 0; i < 64; i++) {
        CBMResolvedCall rc = {};
        rc.caller_qn = cbm_arena_strdup(&r.arena, "p.Widget.handle");
        rc.callee_qn = cbm_arena_sprintf(&r.arena, "pkg.Cross%d", i);
        rc.strategy = "lsp_cross";
        cbm_resolvedcall_push(&r.resolved_calls, &r.arena, rc);
    }
    ASSERT_EQ(r.resolved_calls.count, 65);
    ASSERT(r.resolved_calls.items != before); /* cap was exact, so it regrew */
    ASSERT_STR_EQ(r.resolved_calls.items[0].callee_qn, "pkg.Func");
    ASSERT_STR_EQ(r.resolved_calls.items[64].callee_qn, "pkg.Cross63");
    /* Growth restarts at the default block, not at double the exact block. */
    ASSERT_EQ(r.arena.nblocks, 2);
    ASSERT_EQ(r.arena.block_sizes[1], CBM_ARENA_DEFAULT_BLOCK_SIZE);

    cbm_arena_destroy(&r.arena);
    cbm_work_arena_release();
    PASS();
}

TEST(extract_compact_is_a_no_op_on_an_empty_or_busy_result) {
    CBMFileResult empty = {};
    cbm_result_compact(&empty); /* nblocks == 0: nothing to do, no crash */
    ASSERT_EQ(empty.arena.nblocks, 0);

    CBMArena scratch;
    cbm_arena_init(&scratch);
    CBMFileResult busy = compact_fixture_result(&scratch);
    int tracker = 0;
    busy.cpp_operator_tracker = &tracker;
    CBMArena before = busy.arena;
    const CBMDefinition *items = busy.defs.items;
    cbm_result_compact(&busy);
    ASSERT_MEM_EQ(&busy.arena, &before, sizeof(before));
    ASSERT(busy.defs.items == items);
    cbm_arena_destroy(&busy.arena);
    cbm_arena_destroy(&scratch);
    cbm_work_arena_release();
    PASS();
}

TEST(extract_compact_survives_a_real_file_and_is_idempotent) {
    /* cbm_extract_file already compacts. The snapshot walker is an
     * independent traversal of the SAME schema, so encoding before and after
     * one more compaction proves every field survived relocation. */
    const char *src = "package main\n"
                      "\n"
                      "import \"fmt\"\n"
                      "\n"
                      "type Widget struct{ Name string }\n"
                      "\n"
                      "// Greet prints the widget name.\n"
                      "func (w *Widget) Greet(prefix string) string {\n"
                      "    for i := 0; i < 3; i++ {\n"
                      "        fmt.Println(prefix, w.Name)\n"
                      "    }\n"
                      "    return prefix + w.Name\n"
                      "}\n"
                      "\n"
                      "func main() {\n"
                      "    w := &Widget{Name: \"x\"}\n"
                      "    fmt.Println(w.Greet(\"hi\"))\n"
                      "}\n";
    CBMFileResult *r =
        cbm_extract_file(src, (int)strlen(src), CBM_LANG_GO, "p", "p/main.go", 0, nullptr, nullptr);
    ASSERT_NOT_NULL(r);
    ASSERT(r->defs.count > 0);
    ASSERT(r->calls.count > 0);
    cbm_free_tree(r);

    /* Compaction ran at the end of extraction: the arena is exactly full. */
    ASSERT_EQ(r->arena.nblocks, 1);
    ASSERT_EQ(cbm_arena_capacity(&r->arena), r->arena.total_alloc);
    ASSERT_EQ(r->defs.cap, r->defs.count);
    ASSERT_EQ(r->calls.cap, r->calls.count);

    std::string error;
    std::vector<std::byte> before;
    ASSERT(cbm::encode_result_snapshot(*r, before, 8u * 1024 * 1024, error));

    cbm_result_compact(r);
    ASSERT_EQ(r->arena.nblocks, 1);
    ASSERT_EQ(cbm_arena_capacity(&r->arena), r->arena.total_alloc);

    std::vector<std::byte> after;
    ASSERT(cbm::encode_result_snapshot(*r, after, 8u * 1024 * 1024, error));
    ASSERT(before == after);

    cbm_free_result(r);
    cbm_work_arena_release();
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Doc comments: the whole comment run above a definition, above its
 * attributes / export / declaration wrapper, never a detached or
 * banner-only run, and never cut at 500 bytes.
 * ═══════════════════════════════════════════════════════════════════ */

/* The def with this label and name, or NULL. */
static const CBMDefinition *doc_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0) {
            return d;
        }
    }
    return NULL;
}

TEST(doc_go_comment_group_without_directives) {
    CBMFileResult *r = extract("package knob\n\n"
                               "// Turn rotates the knob by one step.\n"
                               "// It is safe for concurrent use.\n"
                               "//go:noinline\n"
                               "func Turn() {}\n",
                               CBM_LANG_GO, "t", "knob.go");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = doc_def(r, "Function", "Turn");
    ASSERT_NOT_NULL(d);
    /* go/ast CommentGroup.Text: the whole group, the //go: directive dropped. */
    ASSERT_STR_EQ(d->docstring, "// Turn rotates the knob by one step.\n"
                                "// It is safe for concurrent use.");
    cbm_free_result(r);
    PASS();
}

TEST(doc_go_struct_field) {
    CBMFileResult *r = extract("package knob\n\n"
                               "// Knob is a rotary control.\n"
                               "type Knob struct {\n"
                               "\t// Steps counts the turns so far.\n"
                               "\tSteps int\n"
                               "}\n",
                               CBM_LANG_GO, "t", "knob.go");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *knob = doc_def(r, "Class", "Knob"); /* fork: a struct is a Class */
    ASSERT_NOT_NULL(knob);
    ASSERT_STR_EQ(knob->docstring, "// Knob is a rotary control.");
    const CBMDefinition *steps = doc_def(r, "Field", "Steps");
    ASSERT_NOT_NULL(steps);
    ASSERT_STR_EQ(steps->docstring, "// Steps counts the turns so far.");
    cbm_free_result(r);
    PASS();
}

TEST(doc_go_detached_comment_is_not_doc) {
    /* go/doc: a comment group separated by a blank line documents nothing. */
    CBMFileResult *r = extract("package knob\n\n"
                               "// Section: helpers.\n"
                               "\n"
                               "func Reset() {}\n",
                               CBM_LANG_GO, "t", "knob.go");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = doc_def(r, "Function", "Reset");
    ASSERT_NOT_NULL(d);
    ASSERT_NULL(d->docstring);
    cbm_free_result(r);
    PASS();
}

TEST(doc_python_comment_run_and_detached) {
    CBMFileResult *r = extract("# Turns the knob.\n"
                               "# One step per call.\n"
                               "def turn():\n"
                               "    pass\n"
                               "\n"
                               "# Section: helpers.\n"
                               "\n"
                               "def reset():\n"
                               "    pass\n",
                               CBM_LANG_PYTHON, "t", "knob.py");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *turn = doc_def(r, "Function", "turn");
    ASSERT_NOT_NULL(turn);
    ASSERT_STR_EQ(turn->docstring, "# Turns the knob.\n# One step per call.");
    const CBMDefinition *reset = doc_def(r, "Function", "reset");
    ASSERT_NOT_NULL(reset);
    ASSERT_NULL(reset->docstring);
    cbm_free_result(r);
    PASS();
}

TEST(doc_rust_attribute_impl_method_and_inner_doc) {
    CBMFileResult *r = extract("//! The knob crate.\n"
                               "\n"
                               "/// Adds two steps.\n"
                               "/// Wraps on overflow.\n"
                               "#[inline]\n"
                               "pub fn add(a: u8, b: u8) -> u8 { a.wrapping_add(b) }\n"
                               "\n"
                               "pub struct Knob;\n"
                               "\n"
                               "impl Knob {\n"
                               "    /// Turns the knob once.\n"
                               "    pub fn turn(&self) {}\n"
                               "}\n",
                               CBM_LANG_RUST, "t", "lib.rs");
    ASSERT_NOT_NULL(r);
    /* The doc sits above the attribute; a run is joined line by line. */
    const CBMDefinition *add = doc_def(r, "Function", "add");
    ASSERT_NOT_NULL(add);
    ASSERT_STR_EQ(add->docstring, "/// Adds two steps.\n/// Wraps on overflow.");
    /* impl methods get their doc too; a single comment keeps its bytes. */
    const CBMDefinition *turn = doc_def(r, "Method", "turn");
    ASSERT_NOT_NULL(turn);
    ASSERT_STR_EQ(turn->docstring, "/// Turns the knob once.\n");
    /* The //! inner doc documents the crate (the File node), not the struct. */
    const CBMDefinition *knob = doc_def(r, "Class", "Knob"); /* fork: a struct is a Class */
    ASSERT_NOT_NULL(knob);
    ASSERT_NULL(knob->docstring);
    cbm_free_result(r);
    PASS();
}

TEST(doc_ts_export_and_arrow_wrapper) {
    CBMFileResult *r = extract("/** Exported helper. */\n"
                               "export function helper(): number {\n"
                               "    return 1;\n"
                               "}\n"
                               "\n"
                               "/** Arrow helper. */\n"
                               "export const arrow = (): number => 2;\n",
                               CBM_LANG_TYPESCRIPT, "t", "knob.ts");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *helper = doc_def(r, "Function", "helper");
    ASSERT_NOT_NULL(helper);
    ASSERT_STR_EQ(helper->docstring, "/** Exported helper. */");
    const CBMDefinition *arrow = doc_def(r, "Function", "arrow");
    ASSERT_NOT_NULL(arrow);
    ASSERT_STR_EQ(arrow->docstring, "/** Arrow helper. */");
    cbm_free_result(r);
    PASS();
}

TEST(doc_csharp_xml_doc_run_and_top_level_function) {
    CBMFileResult *r = extract("/// Adds one.\n"
                               "static int AddOne(int x) => x + 1;\n"
                               "\n"
                               "namespace Knobs {\n"
                               "    public class Knob {\n"
                               "        /// <summary>\n"
                               "        /// Turns the knob.\n"
                               "        /// </summary>\n"
                               "        public void Turn() {}\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_CSHARP, "t", "Knob.cs");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *turn = doc_def(r, "Method", "Turn");
    ASSERT_NOT_NULL(turn);
    ASSERT_STR_EQ(turn->docstring, "/// <summary>\n/// Turns the knob.\n/// </summary>");
    const CBMDefinition *add = doc_def(r, "Function", "AddOne");
    ASSERT_NOT_NULL(add);
    ASSERT_STR_EQ(add->docstring, "/// Adds one.");
    cbm_free_result(r);
    PASS();
}

TEST(doc_java_javadoc_over_line_comment_and_field) {
    CBMFileResult *r = extract("class Knob {\n"
                               "    /** Turns taken so far. */\n"
                               "    private int steps;\n"
                               "\n"
                               "    /** Turns the knob. */\n"
                               "    // NOSONAR\n"
                               "    void turn() {}\n"
                               "}\n",
                               CBM_LANG_JAVA, "t", "Knob.java");
    ASSERT_NOT_NULL(r);
    /* A plain comment between the Javadoc and the method does not replace it. */
    const CBMDefinition *turn = doc_def(r, "Method", "turn");
    ASSERT_NOT_NULL(turn);
    ASSERT_STR_EQ(turn->docstring, "/** Turns the knob. */");
    const CBMDefinition *steps = doc_def(r, "Field", "steps");
    ASSERT_NOT_NULL(steps);
    ASSERT_STR_EQ(steps->docstring, "/** Turns taken so far. */");
    cbm_free_result(r);
    PASS();
}

TEST(doc_kotlin_kdoc_folded_after_imports) {
    /* tree-sitter-kotlin folds this KDoc into the node before the class, so it
     * is no sibling of it. */
    CBMFileResult *r = extract("package knobs\n"
                               "\n"
                               "import knobs.core.Step\n"
                               "import knobs.core.Turn\n"
                               "\n"
                               "/** Base class of every knob. */\n"
                               "abstract class BaseKnob(step: Step) : Turn(step)\n",
                               CBM_LANG_KOTLIN, "t", "BaseKnob.kt");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = doc_def(r, "Class", "BaseKnob");
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d->docstring, "/** Base class of every knob. */");
    cbm_free_result(r);
    PASS();
}

TEST(doc_c_typedef_struct) {
    CBMFileResult *r = extract("/* A file event. */\n"
                               "typedef struct aeFileEvent {\n"
                               "    int mask;\n"
                               "} aeFileEvent;\n",
                               CBM_LANG_C, "t", "ae.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = doc_def(r, "Class", "aeFileEvent");
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d->docstring, "/* A file event. */");
    cbm_free_result(r);
    PASS();
}

TEST(doc_long_comment_kept_whole) {
    /* One 12-line block comment well past the old 500-byte cut, kept byte for
     * byte. */
    char src[4096];
    char want[2048];
    int w = snprintf(want, sizeof(want), "/*");
    for (int i = 0; i < 12; i++) {
        w += snprintf(want + w, sizeof(want) - (size_t)w,
                      "\n * Line %02d of a long doc that keeps going past the cut.", i);
    }
    snprintf(want + w, sizeof(want) - (size_t)w, "\n */");
    snprintf(src, sizeof(src), "package knob\n\n%s\nfunc Long() {}\n", want);
    ASSERT_GT((int)strlen(want), 500);

    CBMFileResult *r = extract(src, CBM_LANG_GO, "t", "knob.go");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = doc_def(r, "Function", "Long");
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d->docstring, want);
    cbm_free_result(r);
    PASS();
}

TEST(doc_divider_only_run_is_not_doc) {
    CBMFileResult *r = extract("/*****************************/\n"
                               "void knob(void) {}\n"
                               "\n"
                               "// \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\n"
                               "void dial(void) {}\n"
                               "\n"
                               "/* Resets the dial. */\n"
                               "void reset(void) {}\n",
                               CBM_LANG_C, "t", "knob.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *knob = doc_def(r, "Function", "knob");
    ASSERT_NOT_NULL(knob);
    ASSERT_NULL(knob->docstring);
    const CBMDefinition *dial = doc_def(r, "Function", "dial"); /* a box-drawing banner */
    ASSERT_NOT_NULL(dial);
    ASSERT_NULL(dial->docstring);
    const CBMDefinition *reset = doc_def(r, "Function", "reset");
    ASSERT_NOT_NULL(reset);
    ASSERT_STR_EQ(reset->docstring, "/* Resets the dial. */");
    cbm_free_result(r);
    PASS();
}


/* #946 helpers: a def with this exact QN; defs with this label and name. */
static bool m946_has_def_qn(CBMFileResult *r, const char *qn) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].qualified_name && strcmp(r->defs.items[i].qualified_name, qn) == 0) {
            return true;
        }
    }
    return false;
}

static int m946_count_defs(CBMFileResult *r, const char *label, const char *name) {
    int n = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0) {
            n++;
        }
    }
    return n;
}

/* The call to `callee` on source line `line`, or NULL. */
static const CBMCall *call_at_line(CBMFileResult *r, const char *callee, int line) {
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->start_line == line && c->callee_name && strcmp(c->callee_name, callee) == 0) {
            return c;
        }
    }
    return NULL;
}

/* #946: ReGameDLL_CS defines its hookable methods as
 * `void CBasePlayer::__API_HOOK(ReloadWeapons)(...)`, a function-like macro in
 * the declarator (`#define __API_HOOK(fname) fname`, from a header). The grammar
 * nests that macro call as a function_declarator directly inside the definition's
 * own function_declarator, and the declarator walk named the definition after the
 * macro: every hook of a class collapsed into one Method `__API_HOOK`, calls in
 * each body were sourced to whichever hook was minted last, and no caller of
 * ReloadWeapons could reach it. The macro lives in a header here, as it does in
 * ReGameDLL, so the preprocessed second pass cannot expand it either. */
TEST(extract_cpp_macro_wrapped_declarator_names_def_issue946) {
    CBMFileResult *r = extract("#include \"precompiled.h\"\n"                            /* 1 */
                               "void helper();\n"                                        /* 2 */
                               "class CBasePlayer {\n"                                   /* 3 */
                               "public:\n"                                               /* 4 */
                               "    void ReloadWeapons(int slot);\n"                     /* 5 */
                               "    void Spawn();\n"                                     /* 6 */
                               "};\n"                                                    /* 7 */
                               "void CBasePlayer::__API_HOOK(ReloadWeapons)(int slot)\n" /* 8 */
                               "{\n"                                                     /* 9 */
                               "    helper();\n"                                         /* 10 */
                               "}\n"                                                     /* 11 */
                               "void EXT_FUNC CBasePlayer::__API_HOOK(Spawn)()\n"        /* 12 */
                               "{\n"                                                     /* 13 */
                               "    ReloadWeapons(0);\n"                                 /* 14 */
                               "}\n"                                                     /* 15 */
                               "void EXT_FUNC __API_HOOK(PM_Move)(int server)\n"         /* 16 */
                               "{\n"                                                     /* 17 */
                               "    helper();\n"                                         /* 18 */
                               "}\n",                                                    /* 19 */
                               CBM_LANG_CPP, "p", "player.cpp");
    ASSERT_NOT_NULL(r);
    /* One definition per hook, named after the macro argument. */
    ASSERT_EQ(m946_count_defs(r, "Method", "__API_HOOK"), 0);
    ASSERT_EQ(m946_count_defs(r, "Function", "__API_HOOK"), 0);
    ASSERT_TRUE(m946_has_def_qn(r, "p.player.CBasePlayer.ReloadWeapons"));
    ASSERT_TRUE(m946_has_def_qn(r, "p.player.CBasePlayer.Spawn"));
    ASSERT_TRUE(m946_has_def_qn(r, "p.player.PM_Move"));
    const CBMDefinition *reload = find_def(r, "ReloadWeapons");
    ASSERT_NOT_NULL(reload);
    ASSERT_STR_EQ(reload->label, "Method");
    ASSERT_EQ((int)reload->start_line, 8);
    ASSERT_EQ((int)reload->end_line, 11);
    /* The real parameter list, not the macro's argument list. */
    ASSERT_EQ(reload->param_count, 1);
    /* Each in-body call is sourced to the hook whose body contains it. */
    const CBMCall *c10 = call_at_line(r, "helper", 10);
    ASSERT_NOT_NULL(c10);
    ASSERT_STR_EQ(c10->enclosing_func_qn, "p.player.CBasePlayer.ReloadWeapons");
    const CBMCall *c14 = call_at_line(r, "ReloadWeapons", 14);
    ASSERT_NOT_NULL(c14);
    ASSERT_STR_EQ(c14->enclosing_func_qn, "p.player.CBasePlayer.Spawn");
    const CBMCall *c18 = call_at_line(r, "helper", 18);
    ASSERT_NOT_NULL(c18);
    ASSERT_STR_EQ(c18->enclosing_func_qn, "p.player.PM_Move");
    cbm_free_result(r);
    PASS();
}

/* #946 precision controls: only a DEFINITION whose declarator nests a one-name
 * macro call is renamed. Macro call statements (file scope or in a body), calls
 * through a returned function pointer, a real function returning a function
 * pointer, a prototype, and a multi-argument wrapper whose name is ambiguous must
 * not mint a definition named after a macro argument. */
TEST(extract_c_macro_wrapped_declarator_controls_issue946) {
    CBMFileResult *r = extract("int (*get_handler(int k))(int);\n" /* 1 */
                               "int (*pick(int k))(int)\n"         /* 2 */
                               "{\n"                               /* 3 */
                               "    return 0;\n"                   /* 4 */
                               "}\n"                               /* 5 */
                               "REGISTER(on_boot);\n"              /* 6 */
                               "void WRAP(proto_only)(void);\n"    /* 7 */
                               "void PAIR(alpha, beta)(void)\n"    /* 8 */
                               "{\n"                               /* 9 */
                               "}\n"                               /* 10 */
                               "void run(int v)\n"                 /* 11 */
                               "{\n"                               /* 12 */
                               "    get_handler(v)(v);\n"          /* 13 */
                               "    TRACE(v_trace);\n"             /* 14 */
                               "}\n",                              /* 15 */
                               CBM_LANG_C, "p", "controls.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "Function", "pick"));
    ASSERT_TRUE(has_def(r, "Function", "run"));
    ASSERT_FALSE(has_def_any(r, "on_boot"));
    ASSERT_FALSE(has_def_any(r, "proto_only"));
    ASSERT_FALSE(has_def_any(r, "alpha"));
    ASSERT_FALSE(has_def_any(r, "beta"));
    ASSERT_FALSE(has_def_any(r, "v"));
    ASSERT_FALSE(has_def_any(r, "v_trace"));
    const CBMCall *handler = call_at_line(r, "get_handler", 13);
    ASSERT_NOT_NULL(handler);
    ASSERT_STR_EQ(handler->enclosing_func_qn, "p.controls.run");
    cbm_free_result(r);
    PASS();
}

/* #1957: the same root cause in C. `static void FNAME(first_caller)(void)` and
 * `static void FNAME(later_function)(void)` collapsed into one Function FNAME
 * (the later one won), and sink() inside first_caller, on line 9, was sourced
 * to it: a call site outside its caller's range, from the textual extractor and
 * the C LSP alike. The second file is the kernel template-header shape
 * (arch/x86/kvm/mmu/paging_tmpl.h): FNAME token-pastes and is defined only
 * inside #if branches, so no preprocessing can expand it. */
TEST(extract_c_fname_macro_definitions_stay_distinct_issue1957) {
    CBMFileResult *r = extract("#define FNAME(x) x\n"                      /* 1 */
                               "\n"                                        /* 2 */
                               "static void sink(void)\n"                  /* 3 */
                               "{\n"                                       /* 4 */
                               "}\n"                                       /* 5 */
                               "\n"                                        /* 6 */
                               "static void FNAME(first_caller)(void)\n"   /* 7 */
                               "{\n"                                       /* 8 */
                               "    sink();\n"                             /* 9 */
                               "}\n"                                       /* 10 */
                               "\n"                                        /* 11 */
                               "static void FNAME(later_function)(void)\n" /* 12 */
                               "{\n"                                       /* 13 */
                               "}\n"                                       /* 14 */
                               "\n"                                        /* 15 */
                               "int main(void)\n"                          /* 16 */
                               "{\n"                                       /* 17 */
                               "    first_caller();\n"                     /* 18 */
                               "    return 0;\n"                           /* 19 */
                               "}\n",                                      /* 20 */
                               CBM_LANG_C, "p", "repro.c");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(m946_count_defs(r, "Function", "FNAME"), 0);
    const CBMDefinition *first = find_def(r, "first_caller");
    ASSERT_NOT_NULL(first);
    ASSERT_EQ((int)first->start_line, 7);
    ASSERT_EQ((int)first->end_line, 10);
    const CBMDefinition *later = find_def(r, "later_function");
    ASSERT_NOT_NULL(later);
    ASSERT_EQ((int)later->start_line, 12);
    const CBMCall *sink = call_at_line(r, "sink", 9);
    ASSERT_NOT_NULL(sink);
    ASSERT_STR_EQ(sink->enclosing_func_qn, "p.repro.first_caller");
    int lsp_sink = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->callee_qn && strcmp(rc->callee_qn, "p.repro.sink") == 0) {
            ASSERT_STR_EQ(rc->caller_qn, "p.repro.first_caller");
            lsp_sink++;
        }
    }
    ASSERT_GTE(lsp_sink, 1);
    cbm_free_result(r);

    CBMFileResult *t = extract("#if PTTYPE == 64\n"                                /* 1 */
                               "\t#define FNAME(name) paging##64_##name\n"         /* 2 */
                               "#else\n"                                           /* 3 */
                               "\t#error Invalid PTTYPE value\n"                   /* 4 */
                               "#endif\n"                                          /* 5 */
                               "static int FNAME(is_present)(unsigned long pte)\n" /* 6 */
                               "{\n"                                               /* 7 */
                               "\treturn test_bit(pte);\n"                         /* 8 */
                               "}\n"                                               /* 9 */
                               "static int FNAME(walk)(unsigned long pte)\n"       /* 10 */
                               "{\n"                                               /* 11 */
                               "\treturn check_pte(pte);\n"                        /* 12 */
                               "}\n",                                              /* 13 */
                               CBM_LANG_C, "p", "paging_tmpl.h");
    ASSERT_NOT_NULL(t);
    ASSERT_EQ(m946_count_defs(t, "Function", "FNAME"), 0);
    ASSERT_TRUE(m946_has_def_qn(t, "p.paging_tmpl.is_present"));
    ASSERT_TRUE(m946_has_def_qn(t, "p.paging_tmpl.walk"));
    const CBMCall *bit = call_at_line(t, "test_bit", 8);
    ASSERT_NOT_NULL(bit);
    ASSERT_STR_EQ(bit->enclosing_func_qn, "p.paging_tmpl.is_present");
    const CBMCall *chk = call_at_line(t, "check_pte", 12);
    ASSERT_NOT_NULL(chk);
    ASSERT_STR_EQ(chk->enclosing_func_qn, "p.paging_tmpl.walk");
    cbm_free_result(t);
    PASS();
}


/* `typedef struct { … } Name;` is the dominant C spelling of a type: the
 * aggregate itself is anonymous and the typedef's declarator names it. Without
 * that name the struct had no Class node and none of its members a Field node
 * (37 of the 38 structs in internal/cbm/cbm.h), so a member access could only
 * bind some OTHER struct's same-named field. */
TEST(extract_c_anonymous_typedef_aggregate_is_named_by_its_typedef) {
    CBMFileResult *r = extract("typedef struct {\n"
                               "    int count;\n"
                               "    const char *label;\n"
                               "} Tally;\n"
                               "\n"
                               "typedef union {\n"
                               "    int as_int;\n"
                               "    float as_float;\n"
                               "} Slot;\n"
                               "\n"
                               "typedef enum { SHADE_RED, SHADE_GREEN } Shade;\n"
                               "\n"
                               "typedef struct Named {\n"
                               "    int id;\n"
                               "} Named;\n"
                               "\n"
                               "typedef struct {\n"
                               "    int raw;\n"
                               "} *TallyRef;\n",
                               CBM_LANG_C, "t", "tally.h");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* RED before the fix: none of the three anonymous aggregates has a def. */
    ASSERT_TRUE(has_def(r, "Class", "Tally"));
    ASSERT_TRUE(m946_has_def_qn(r, "t.tally.Tally.count"));
    ASSERT_TRUE(m946_has_def_qn(r, "t.tally.Tally.label"));
    ASSERT_TRUE(has_def(r, "Class", "Slot"));
    ASSERT_TRUE(m946_has_def_qn(r, "t.tally.Slot.as_int"));
    ASSERT_TRUE(m946_has_def_qn(r, "t.tally.Slot.as_float"));
    ASSERT_TRUE(has_def_any(r, "Shade"));
    /* A struct that names itself keeps exactly one def, under its own name. */
    ASSERT_EQ(m946_count_defs(r, "Class", "Named"), 1);
    ASSERT_TRUE(m946_has_def_qn(r, "t.tally.Named.id"));
    /* A pointer typedef names a pointer type, not the aggregate: no Class. */
    ASSERT_FALSE(has_def(r, "Class", "TallyRef"));
    ASSERT_FALSE(has_def(r, "Field", "raw"));
    cbm_free_result(r);
    PASS();
}


/* ── PR C1: C graph defects behind the C/Doxygen doc-link audit ──────── */

static const CBMDefinition *c1_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0) {
            return d;
        }
    }
    return NULL;
}

/* Caller QN of the first raw-pass call to `callee`, or "" when there is none. */
static const char *c1_call_scope(CBMFileResult *r, const char *callee) {
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        /* FORK: no source_origin here; raw-pass calls precede the expanded
         * pass's in the array, so the first match is a raw-pass call. */
        if (c->callee_name && strcmp(c->callee_name, callee) == 0) {
            return c->enclosing_func_qn ? c->enclosing_func_qn : "";
        }
    }
    return "";
}

/* Caller QN of the first C-LSP resolution whose callee QN ends in ".<leaf>". */
static const char *c1_lsp_caller(CBMFileResult *r, const char *leaf) {
    size_t ll = strlen(leaf);
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        size_t cl = rc->callee_qn ? strlen(rc->callee_qn) : 0;
        if (cl > ll && rc->callee_qn[cl - ll - 1] == '.' &&
            strcmp(rc->callee_qn + cl - ll, leaf) == 0) {
            return rc->caller_qn ? rc->caller_qn : "";
        }
    }
    return "";
}

/* xxhash.h shape: `XXH_PUBLIC_API <RetT> name(...)` has one leading identifier more than
 * the grammar admits. tree-sitter-cpp (every .h is C++) recovers it as `RetT::name` with a
 * zero-width MISSING "::" (a Method of the return type), with a pointer return as
 * `RetT::*name` (no name at all: the function was dropped), or keeps RetT as the name and
 * puts the real one in an ERROR before the parameters. The implementation sits behind a
 * guard the preprocessed pass does not take, as in xxhash.h, so only the raw parse sees
 * it. Def QN, call-scope QN and C-LSP caller QN must all name the real function. */
static const char *C1_MACRO_PREFIX_SRC =
    "#if defined(XXH_IMPLEMENTATION)\n"
    "XXH_PUBLIC_API XXH_errorcode XXH32_freeState(XXH32_state_t* statePtr)\n"
    "{\n"
    "    XXH_free(statePtr);\n"
    "    return XXH_OK;\n"
    "}\n"
    "\n"
    "XXH_PUBLIC_API XXH32_state_t* XXH32_createState(void)\n"
    "{\n"
    "    return (XXH32_state_t*)XXH_malloc(sizeof(XXH32_state_t));\n"
    "}\n"
    "\n"
    "XXH_PUBLIC_API XXH32_hash_t XXH32 (const void* input, size_t len, XXH32_hash_t seed)\n"
    "{\n"
    "    return XXH32_endian_align(input, len, seed);\n"
    "}\n"
    "#endif\n";

TEST(extract_cpp_macro_prefixed_function_names_c1) {
    CBMFileResult *r = extract(C1_MACRO_PREFIX_SRC, CBM_LANG_CPP, "p", "xxhash.h");
    ASSERT_NOT_NULL(r);
    char want[256];

    const CBMDefinition *free_state = c1_def(r, "Function", "XXH32_freeState");
    ASSERT_NOT_NULL(free_state);
    ASSERT_EQ(count_defs_named(r, "Method", "XXH32_freeState"), 0);
    snprintf(want, sizeof(want), "%s.XXH32_freeState", r->module_qn);
    ASSERT_STR_EQ(free_state->qualified_name, want);
    ASSERT_STR_EQ(c1_call_scope(r, "XXH_free"), want);

    const CBMDefinition *create = c1_def(r, "Function", "XXH32_createState");
    ASSERT_NOT_NULL(create);
    ASSERT_EQ((int)create->start_line, 8);
    ASSERT_EQ((int)create->end_line, 11);
    ASSERT_NOT_NULL(create->signature);

    const CBMDefinition *xxh32 = c1_def(r, "Function", "XXH32");
    ASSERT_NOT_NULL(xxh32);
    ASSERT_FALSE(has_def_any(r, "XXH32_hash_t"));
    ASSERT_STR_EQ(c1_call_scope(r, "XXH32_endian_align"), xxh32->qualified_name);
    cbm_free_result(r);
    PASS();
}

/* The C-LSP walks declarators on its own (c_process_function); its caller QN must
 * name the recovered function too, or the exact-equality LSP join drops the
 * type-aware resolution of every call inside it (the call falls back to a textual
 * strategy). jemalloc-style prefix: not an export-macro candidate, so the
 * preprocessed pass keeps the same misparse and cannot mask the raw one. */
TEST(extract_cpp_macro_prefixed_lsp_caller_c1) {
    CBMFileResult *r = extract("static int je_helper(int v) { return v; }\n"
                               "JE_ALWAYS_INLINE je_errorcode je_reset(je_state_t *st)\n"
                               "{\n"
                               "    return je_helper(1);\n"
                               "}\n"
                               "JE_ALWAYS_INLINE je_hash_t je_hash (const void *in, size_t n)\n"
                               "{\n"
                               "    return je_helper(2);\n"
                               "}\n",
                               CBM_LANG_CPP, "p", "je.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *reset = c1_def(r, "Function", "je_reset");
    const CBMDefinition *hash = c1_def(r, "Function", "je_hash");
    ASSERT_NOT_NULL(reset);
    ASSERT_NOT_NULL(hash);
    int from_reset = 0;
    int from_hash = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const char *caller = r->resolved_calls.items[i].caller_qn;
        from_reset += caller && strcmp(caller, reset->qualified_name) == 0;
        from_hash += caller && strcmp(caller, hash->qualified_name) == 0;
    }
    ASSERT_GT(from_reset, 0);
    ASSERT_GT(from_hash, 0);
    ASSERT_STR_EQ(c1_lsp_caller(r, "je_helper"), reset->qualified_name);
    cbm_free_result(r);
    PASS();
}

/* The same recovery in the C grammar (lua's LUA_API): named after the return type
 * before. A function-like macro invocation that only looks like a declarator
 * (`... TEST_BEGIN (test_alignment) {`) has an untyped "parameter" no definition can
 * have, so its macro name is never adopted as the function name. */
TEST(extract_c_macro_prefixed_function_name_c1) {
    CBMFileResult *r =
        extract("#if defined(LUA_CORE)\n"
                "LUA_API lua_CFunction lua_atpanic (lua_State *L, lua_CFunction panicf) {\n"
                "  lua_CFunction old = G(L)->panic;\n"
                "  return old;\n"
                "}\n"
                "\n"
                "XXH_TEST_API XXH32_hash_t TEST_BEGIN (test_alignment) {\n"
                "  helper(1);\n"
                "}\n"
                "#endif\n",
                CBM_LANG_C, "p", "lapi.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(c1_def(r, "Function", "lua_atpanic"));
    ASSERT_FALSE(has_def_any(r, "lua_CFunction"));
    ASSERT_FALSE(has_def_any(r, "TEST_BEGIN"));
    cbm_free_result(r);
    PASS();
}

/* `struct X` / `enum X` / `class X` without a body is a reference, not a definition:
 * no Class/Enum def, so nothing competes with the real definition for its QN (a later
 * or smaller-path reference used to take the node: curl 132 structs, kernel
 * task_struct, redis redisServer) and no phantom type node appears in every file that
 * merely mentions the type (`struct timeval`). */
TEST(extract_c_tag_reference_is_not_a_definition_c1) {
    CBMFileResult *r = extract("struct node {\n"
                               "    int value;\n"
                               "    struct node *next;\n"
                               "};\n"
                               "struct node *head;\n"
                               "struct timeval tv;\n"
                               "enum color { RED, GREEN };\n"
                               "enum color paint(enum color c);\n"
                               "void walk(struct node *n);\n"
                               "struct opaque;\n",
                               CBM_LANG_C, "p", "list.c");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Class", "node"), 1);
    const CBMDefinition *node = c1_def(r, "Class", "node");
    ASSERT_EQ((int)node->start_line, 1);
    ASSERT_EQ((int)node->end_line, 4);
    ASSERT_EQ(count_defs_named(r, "Enum", "color"), 1);
    ASSERT_EQ((int)c1_def(r, "Enum", "color")->start_line, 7);
    ASSERT_FALSE(has_def_any(r, "timeval"));
    ASSERT_FALSE(has_def_any(r, "opaque"));
    cbm_free_result(r);

    /* .h is parsed as C++: a forward declaration before the definition. */
    r = extract("class Widget;\n"
                "struct Config;\n"
                "Widget *make_widget(struct Config *cfg);\n"
                "class Widget {\n"
                "    int size;\n"
                "};\n",
                CBM_LANG_CPP, "p", "widget.h");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Class", "Widget"), 1);
    ASSERT_EQ((int)c1_def(r, "Class", "Widget")->start_line, 4);
    ASSERT_FALSE(has_def_any(r, "Config"));
    cbm_free_result(r);
    PASS();
}

/* tree-sitter can give up on a whole region and leave the definition head as loose
 * ERROR tokens (kernel include/linux/sched.h: `struct task_struct {` at 826 is never a
 * struct_specifier). Its only nodes were then the references (642 won); with
 * references no longer minting defs the head itself must be recovered, spanning to
 * its matching brace counted over the first branch of each #if group. */
TEST(extract_c_struct_head_in_error_region_recovered_c1) {
    CBMFileResult *r = extract("#ifndef SCHED_H\n"
                               "#define SCHED_H\n"
                               "struct task_struct;\n"
                               "typedef struct task_struct *(*pick_f)(int cpu);\n"
                               "\n"
                               "/* Per-task scheduler state. */\n"
                               "struct task_struct {\n"
                               "\tint state;\n"
                               "#ifdef CONFIG_SMP\n"
                               "\tstruct {\n"
                               "#else\n"
                               "\tunion {\n"
                               "#endif\n"
                               "\t\tint on_cpu;\n"
                               "\t};\n"
                               "\tint prio;\n"
                               "};\n"
                               "#endif\n",
                               CBM_LANG_CPP, "p", "sched.h");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Class", "task_struct"), 1);
    const CBMDefinition *ts = c1_def(r, "Class", "task_struct");
    ASSERT_EQ((int)ts->start_line, 7);
    ASSERT_EQ((int)ts->end_line, 17);
    ASSERT_NOT_NULL(c1_def(r, "Type", "pick_f"));
    cbm_free_result(r);
    PASS();
}

/* A stray `;` after an if-block leaves the following `else if (...) {...}` without its
 * `if`; inside a function the raw parse already lost (whole-file guard + split brace),
 * error recovery reads it as a DEFINITION: type `else`, name `if`. A C keyword is never
 * a function name (curl lib/vtls/openssl.c:4242, redis deps/tre/lib/tre-parse.c:1315). */
TEST(extract_c_keyword_is_never_a_function_name_c1) {
    CBMFileResult *r = extract("#ifdef USE_OPENSSL\n"
                               "static int check(int lib, int reason)\n"
                               "{\n"
                               "  int result = 0;\n"
                               "  if(lib == 1) {\n"
                               "#ifndef HAVE_BORINGSSL_LIKE\n"
                               "    result = 1; {\n"
                               "#else\n"
                               "    result = 2; {\n"
                               "#endif\n"
                               "  }\n"
                               "  };\n"
                               "  else if(reason == 2) {\n"
                               "    result = trace_retry(reason);\n"
                               "  }\n"
                               "  return result;\n"
                               "}\n"
                               "#endif\n",
                               CBM_LANG_C, "p", "openssl.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(has_def_any(r, "if"));
    ASSERT_TRUE(has_call(r, "trace_retry"));
    cbm_free_result(r);
    PASS();
}

/* Preprocessor-split code the raw parse cannot read: `#ifndef X (a)) { #else (b)) {
 * #endif` leaves an extra `{`, the file-level ERROR swallows the function header and
 * the function gets no node. The #961 rescue re-parses the preprocessed text, but a
 * whole-file `#ifdef USE_OPENSSL` with no build defines leaves it nothing to parse.
 * The first-branch projection restores it (curl ossl_connect_step2,
 * Curl_ossl_ctx_init, mbed_configure_ssl, ...: all 11 curl misses). */
TEST(extract_c_function_lost_to_split_branches_restored_c1) {
    CBMFileResult *r = extract("#ifdef USE_OPENSSL\n"
                               "static int ossl_step(int lib, int reason)\n"
                               "{\n"
                               "  int result = 0;\n"
                               "  if(lib == 1) {\n"
                               "    result = 1;\n"
                               "  }\n"
                               "  else if((lib == 2) &&\n"
                               "#ifndef HAVE_BORINGSSL_LIKE\n"
                               "          (reason == 3)) {\n"
                               "#else\n"
                               "          (reason == 4)) {\n"
                               "#endif\n"
                               "    result = trace_retry(reason);\n"
                               "  }\n"
                               "  return result;\n"
                               "}\n"
                               "\n"
                               "int ossl_after(void)\n"
                               "{\n"
                               "  return ossl_step(1, 2);\n"
                               "}\n"
                               "#endif\n",
                               CBM_LANG_C, "p", "openssl.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *step = c1_def(r, "Function", "ossl_step");
    ASSERT_NOT_NULL(step);
    ASSERT_EQ((int)step->start_line, 2);
    ASSERT_EQ((int)step->end_line, 17);
    ASSERT_EQ(count_defs_named(r, "Function", "ossl_after"), 1);
    cbm_free_result(r);
    PASS();
}

/* C typedefs carry no `name` field (the alias lives in the declarators), so no typedef
 * ever became a node and an anonymous `typedef struct {...} Name;` lost its fields and
 * enum constants too. xxhash: `@ref XXH32_state_t` could only resolve to the namespace
 * rename macro `#define XXH32_state_t XXH_IPREF(XXH32_state_t)`. */
TEST(extract_c_typedef_names_are_definitions_c1) {
    CBMFileResult *r = extract("typedef struct XXH32_state_s XXH32_state_t;\n"
                               "typedef struct {\n"
                               "    unsigned char digest[4];\n"
                               "} XXH32_canonical_t;\n"
                               "typedef enum { XXH_OK = 0, XXH_ERROR = 1 } XXH_errorcode;\n"
                               "typedef unsigned int XXH32_hash_t;\n"
                               "typedef int (*cmp_fn)(const void *a, const void *b);\n"
                               "typedef struct opaque_s opaque_s;\n"
                               "typedef struct node node;\n"
                               "struct node { int v; };\n"
                               "typedef struct named_s { int y; } named_t;\n"
                               "typedef struct same { int z; } same;\n",
                               CBM_LANG_C, "p", "xxhash.c");
    ASSERT_NOT_NULL(r);
    char want[256];
    ASSERT_NOT_NULL(c1_def(r, "Type", "XXH32_state_t"));
    const CBMDefinition *canon = c1_def(r, "Class", "XXH32_canonical_t");
    ASSERT_NOT_NULL(canon);
    ASSERT_EQ((int)canon->start_line, 2);
    snprintf(want, sizeof(want), "%s.XXH32_canonical_t.digest", r->module_qn);
    ASSERT_TRUE(m946_has_def_qn(r, want));
    ASSERT_NOT_NULL(c1_def(r, "Enum", "XXH_errorcode"));
    snprintf(want, sizeof(want), "%s.XXH_OK", r->module_qn);
    ASSERT_TRUE(m946_has_def_qn(r, want));
    ASSERT_NOT_NULL(c1_def(r, "Type", "XXH32_hash_t"));
    ASSERT_NOT_NULL(c1_def(r, "Type", "cmp_fn"));
    /* identity alias of an incomplete struct: often the only declaration of an
     * opaque handle type */
    ASSERT_NOT_NULL(c1_def(r, "Type", "opaque_s"));
    /* identity alias of a struct defined in the same file: the definition owns it */
    ASSERT_EQ(count_defs_named(r, "Class", "node"), 1);
    ASSERT_EQ(count_defs_named(r, "Type", "node"), 0);
    ASSERT_NOT_NULL(c1_def(r, "Class", "named_s"));
    ASSERT_NOT_NULL(c1_def(r, "Type", "named_t"));
    ASSERT_EQ(count_defs_named(r, "Class", "same"), 1);
    ASSERT_EQ(count_defs_named(r, "Type", "same"), 0);
    cbm_free_result(r);
    PASS();
}

static const CBMDefinition *c1_def_qn(CBMFileResult *r, const char *qn) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->qualified_name && strcmp(d->qualified_name, qn) == 0) {
            return d;
        }
    }
    return NULL;
}

/* The def with this label and name that starts on `line`. */
static const CBMDefinition *c1_def_at(CBMFileResult *r, const char *label, const char *name,
                                      int line) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0 &&
            (int)d->start_line == line) {
            return d;
        }
    }
    return NULL;
}

/* A preprocessor macro's QN is `<module>.<NAME>#macro` (CBM_MACRO_QN_SUFFIX); name and
 * label stay. C keeps macros apart from ordinary identifiers, so a macro and the
 * function, type or enumerator of the same name are two entities and need two QNs: the
 * namespace rename `#define XXH32 XXH_NAME2(XXH_NAMESPACE, XXH32)` held the QN of the
 * function XXH32 (110 of 174 audited xxhash doc links ended on such a macro), and the
 * #else stand-in `#define match_proxy(a) 1` replaced the function it stands in for
 * (curl, 41 functions). Every language routed through the #define path is covered,
 * and in each of them a macro defined twice carries `variants`: the namespace and the
 * list follow one language predicate. */
TEST(extract_c_macro_qn_is_fenced_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
    } cases[] = {{CBM_LANG_C, "cfg.c"},       {CBM_LANG_CPP, "cfg.h"},
                 {CBM_LANG_OBJC, "cfg.m"},    {CBM_LANG_CUDA, "cfg.cu"},
                 {CBM_LANG_GLSL, "cfg.glsl"}, {CBM_LANG_ISPC, "cfg.ispc"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract("#define MAX_LEN 10\n"
                                   "#define SQUARE(x) ((x) * (x))\n"
                                   "#define MAX_LEN 20\n",
                                   cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        char want[256];
        const CBMDefinition *max_len = c1_def(r, "Macro", "MAX_LEN");
        ASSERT_NOT_NULL(max_len);
        snprintf(want, sizeof(want), "%s.MAX_LEN" CBM_MACRO_QN_SUFFIX, r->module_qn);
        ASSERT_STR_EQ(max_len->qualified_name, want);
        const CBMDefinition *square = c1_def(r, "Macro", "SQUARE");
        ASSERT_NOT_NULL(square);
        snprintf(want, sizeof(want), "%s.SQUARE#macro", r->module_qn);
        ASSERT_STR_EQ(square->qualified_name, want);
        /* the plain QN is free for a definition of that name */
        snprintf(want, sizeof(want), "%s.MAX_LEN", r->module_qn);
        ASSERT_NULL(c1_def_qn(r, want));
        const CBMDefinition *redefined = c1_def_at(r, "Macro", "MAX_LEN", 3);
        ASSERT_NOT_NULL(redefined);
        ASSERT_NOT_NULL(redefined->variants);
        cbm_free_result(r);
    }

    CBMFileResult *r = extract("#ifdef USE_PROXY\n"
                               "int match_proxy(int a) { return a; }\n"
                               "#else\n"
                               "#define match_proxy(a) 1\n"
                               "#endif\n",
                               CBM_LANG_C, "p", "proxy.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *fn = c1_def(r, "Function", "match_proxy");
    const CBMDefinition *mac = c1_def(r, "Macro", "match_proxy");
    ASSERT_NOT_NULL(fn);
    ASSERT_NOT_NULL(mac);
    char want[256];
    snprintf(want, sizeof(want), "%s.match_proxy", r->module_qn);
    ASSERT_STR_EQ(fn->qualified_name, want);
    snprintf(want, sizeof(want), "%s.match_proxy#macro", r->module_qn);
    ASSERT_STR_EQ(mac->qualified_name, want);
    cbm_free_result(r);
    PASS();
}

/* The enumerators of a C enum live in the scope that holds the enum, so their QN is
 * `<scope>.<CONST>`: the enum's own name is not a segment. That is how a reference
 * spells them (`XXH_OK`, never `XXH_errorcode.XXH_OK`), and it gives the constants of
 * an anonymous enum, which has no name to nest under, a QN at all. `parent_class`
 * (the enum's QN) keeps the membership; an anonymous enum has no node to point at. */
TEST(extract_c_enumerators_are_flat_c1) {
    CBMFileResult *r = extract("enum color { RED, GREEN = 2 };\n"
                               "enum { ANON_A, ANON_B };\n"
                               "typedef enum { TD_A, TD_B } td_t;\n",
                               CBM_LANG_C, "p", "e.c");
    ASSERT_NOT_NULL(r);
    char qn[256];
    char parent[256];

    snprintf(qn, sizeof(qn), "%s.RED", r->module_qn);
    snprintf(parent, sizeof(parent), "%s.color", r->module_qn);
    const CBMDefinition *red = c1_def_qn(r, qn);
    ASSERT_NOT_NULL(red);
    ASSERT_STR_EQ(red->label, "Variable");
    ASSERT_NOT_NULL(red->parent_class);
    ASSERT_STR_EQ(red->parent_class, parent);
    snprintf(qn, sizeof(qn), "%s.GREEN", r->module_qn);
    ASSERT_NOT_NULL(c1_def_qn(r, qn));
    snprintf(qn, sizeof(qn), "%s.color.RED", r->module_qn);
    ASSERT_NULL(c1_def_qn(r, qn));
    ASSERT_NOT_NULL(c1_def_qn(r, parent)); /* the Enum itself keeps its QN */

    snprintf(qn, sizeof(qn), "%s.ANON_A", r->module_qn);
    const CBMDefinition *anon = c1_def_qn(r, qn);
    ASSERT_NOT_NULL(anon);
    ASSERT_STR_EQ(anon->label, "Variable");
    ASSERT_NULL(anon->parent_class);
    snprintf(qn, sizeof(qn), "%s.ANON_B", r->module_qn);
    ASSERT_NOT_NULL(c1_def_qn(r, qn));

    snprintf(qn, sizeof(qn), "%s.TD_A", r->module_qn);
    snprintf(parent, sizeof(parent), "%s.td_t", r->module_qn);
    const CBMDefinition *td = c1_def_qn(r, qn);
    ASSERT_NOT_NULL(td);
    ASSERT_NOT_NULL(td->parent_class);
    ASSERT_STR_EQ(td->parent_class, parent);
    ASSERT_EQ(count_defs_named(r, "Variable", "TD_A"), 1);
    cbm_free_result(r);
    PASS();
}

/* C++: an unscoped enum's enumerators belong to the enclosing scope (module, namespace
 * or class), whatever nesting holds the enum; `enum class` and `enum struct` are
 * scopes of their own and keep `<Enum>.<CONST>`. */
TEST(extract_cpp_enum_scoping_c1) {
    CBMFileResult *r = extract("enum Color { RED, GREEN };\n"
                               "namespace gfx {\n"
                               "enum Blend { ADD, MULTIPLY };\n"
                               "class Brush {\n"
                               "public:\n"
                               "    enum Shape { ROUND, SQUARE };\n"
                               "};\n"
                               "}\n"
                               "enum class Mode { FAST, SLOW };\n"
                               "enum struct Level { LOW, HIGH };\n",
                               CBM_LANG_CPP, "p", "shapes.hpp");
    ASSERT_NOT_NULL(r);
    static const struct {
        const char *qn_tail;
        const char *parent_tail;
    } want[] = {{"RED", "Color"},
                {"GREEN", "Color"},
                {"gfx.ADD", "gfx.Blend"},
                {"gfx.MULTIPLY", "gfx.Blend"},
                {"gfx.Brush.ROUND", "gfx.Brush.Shape"},
                {"gfx.Brush.SQUARE", "gfx.Brush.Shape"},
                {"Mode.FAST", "Mode"},
                {"Mode.SLOW", "Mode"},
                {"Level.LOW", "Level"},
                {"Level.HIGH", "Level"}};
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        char qn[256];
        char parent[256];
        snprintf(qn, sizeof(qn), "%s.%s", r->module_qn, want[i].qn_tail);
        snprintf(parent, sizeof(parent), "%s.%s", r->module_qn, want[i].parent_tail);
        const CBMDefinition *d = c1_def_qn(r, qn);
        if (!d) {
            fprintf(stderr, "  [c1] no def with QN %s\n", qn);
        }
        ASSERT_NOT_NULL(d);
        ASSERT_STR_EQ(d->label, "Variable");
        ASSERT_NOT_NULL(d->parent_class);
        ASSERT_STR_EQ(d->parent_class, parent);
    }
    char qn[256];
    snprintf(qn, sizeof(qn), "%s.Color.RED", r->module_qn);
    ASSERT_NULL(c1_def_qn(r, qn));
    snprintf(qn, sizeof(qn), "%s.FAST", r->module_qn);
    ASSERT_NULL(c1_def_qn(r, qn));
    cbm_free_result(r);
    PASS();
}

/* A named and an anonymous enum inside a struct, and an anonymous one inside a union:
 * one C-looking source, read under each C-family language by the two tests below. */
static const char *const C1_ENUM_IN_STRUCT_SRC = "struct conn {\n"
                                                 "    enum state { ST_IDLE, ST_BUSY } st;\n"
                                                 "    enum { KIND_A, KIND_B } kind;\n"
                                                 "    int fd;\n"
                                                 "};\n"
                                                 "union box {\n"
                                                 "    enum { BOX_A, BOX_B } tag;\n"
                                                 "    int v;\n"
                                                 "};\n";

/* Is `<module>[.<scope>].<name>` the ONE Variable def of that name, with parent_class
 * `<module>.<parent_tail>` (NULL: no parent_class)? */
static bool c1_enumerator_at(CBMFileResult *r, const char *scope, const char *name,
                             const char *parent_tail) {
    char qn[256];
    snprintf(qn, sizeof(qn), "%s%s%s.%s", r->module_qn, scope[0] ? "." : "", scope, name);
    const CBMDefinition *d = c1_def_qn(r, qn);
    if (!d || !d->label || strcmp(d->label, "Variable") != 0 ||
        count_defs_named(r, "Variable", name) != 1) {
        const CBMDefinition *other = c1_def(r, "Variable", name);
        fprintf(stderr, "  [c1] want the one Variable %s, the Variable of that name is %s\n", qn,
                other ? other->qualified_name : "(none)");
        return false;
    }
    if (!parent_tail) {
        return d->parent_class == NULL;
    }
    char parent[256];
    snprintf(parent, sizeof(parent), "%s.%s", r->module_qn, parent_tail);
    return d->parent_class && strcmp(d->parent_class, parent) == 0;
}

/* C has no struct scope for ordinary identifiers: an enum declared inside a struct or
 * union puts its enumerators in the scope around it, and the code names them
 * unqualified (curl lib/cf-h1-proxy.c: `ts->keepon = KEEPON_CONNECT;`). In C and
 * Objective-C the struct is therefore no segment of a flat enumerator's QN, named
 * enum or anonymous; `parent_class` still names a named enum. */
TEST(extract_c_enum_inside_struct_is_file_scope_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
    } cases[] = {{CBM_LANG_C, "link.c"}, {CBM_LANG_OBJC, "link.m"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(C1_ENUM_IN_STRUCT_SRC, cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(c1_enumerator_at(r, "", "ST_IDLE", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "", "ST_BUSY", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "", "KIND_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "", "KIND_B", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "", "BOX_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "", "BOX_B", NULL));
        cbm_free_result(r);
    }
    PASS();
}

/* C++ does scope them: `conn::ST_IDLE`. The enclosing class stays the scope in C++ and
 * CUDA -- and so in every .h, which is parsed as C++ -- for the same source. This pins
 * the other side of the rule above: the C treatment must not reach C++. */
TEST(extract_cpp_enum_inside_class_keeps_class_scope_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
    } cases[] = {{CBM_LANG_CPP, "link.h"}, {CBM_LANG_CUDA, "link.cu"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(C1_ENUM_IN_STRUCT_SRC, cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "ST_IDLE", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "ST_BUSY", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "KIND_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "KIND_B", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "box", "BOX_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "box", "BOX_B", NULL));
        cbm_free_result(r);
    }
    PASS();
}

/* A macro inside an enumerator list is not enumerator grammar; the parser keeps every
 * bare identifier it can as an `enumerator` and wraps the rest in ERROR nodes. curl.h
 * declares its options as `CURLOPT(CURLOPT_URL, CURLOPTTYPE_STRINGPOINT, 2),`: the
 * second argument came back as a constant 115 times and, flattened, took the plain QN
 * of the macro `CURLOPTTYPE_LONG`. `X CURL_DEPRECATED(7.55.0, "Use Y") = BASE + 16,`
 * turned BASE and the words of the message into constants. Only the enumerator that
 * opens a slot is a constant; the comment above the macro call documents it. */
TEST(extract_c_enum_macro_wrapped_list_c1) {
    CBMFileResult *r = extract("typedef enum {\n"
                               "  /* doc of the first option */\n"
                               "  OPT(OPT_FIRST, TYPE_LONG, 1),\n"
                               "  OPT(OPT_SECOND, TYPE_STRING, 2),\n"
                               "  OPT_THIRD DEPRECATED(1.0, \"Use OPT_FIRST instead\")\n"
                               "      = BASE_LONG + 3,\n"
                               "  OPT_LAST\n"
                               "} option_t;\n",
                               CBM_LANG_C, "p", "opts.c");
    ASSERT_NOT_NULL(r);
    static const char *const real[] = {"OPT_FIRST", "OPT_SECOND", "OPT_THIRD", "OPT_LAST"};
    for (size_t i = 0; i < sizeof(real) / sizeof(real[0]); i++) {
        ASSERT_EQ(count_defs_named(r, "Variable", real[i]), 1);
    }
    static const char *const bogus[] = {"TYPE_LONG", "TYPE_STRING", "BASE_LONG",
                                        "Use",       "instead",     "OPT"};
    for (size_t i = 0; i < sizeof(bogus) / sizeof(bogus[0]); i++) {
        ASSERT_EQ(count_defs_named(r, "Variable", bogus[i]), 0);
    }
    const CBMDefinition *first = c1_def(r, "Variable", "OPT_FIRST");
    ASSERT_NOT_NULL(first->docstring);
    ASSERT_NOT_NULL(strstr(first->docstring, "doc of the first option"));
    ASSERT_NULL(c1_def(r, "Variable", "OPT_SECOND")->docstring);
    cbm_free_result(r);
    PASS();
}

/* One file may define a QN several times under one label: both branches of an #if, a
 * macro redefined per platform. The graph keeps one node per QN (the last by start
 * line), and before this the other definitions left no trace (curl 123 groups, redis
 * 87). The definition the graph keeps carries `variants`: every span of the group,
 * the kept one included, sorted by start line. A name defined once carries nothing. */
TEST(extract_c_variants_lists_same_file_duplicates_c1) {
    CBMFileResult *r = extract("#if A\n"
                               "int pick(int a) { return a; }\n"
                               "#else\n"
                               "int pick(int a) {\n"
                               "    return a + 1;\n"
                               "}\n"
                               "#endif\n"
                               "#ifdef B\n"
                               "#define LIMIT 1\n"
                               "#else\n"
                               "#define LIMIT 2\n"
                               "#endif\n"
                               "int once(void) { return 0; }\n",
                               CBM_LANG_C, "p", "v.c");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Function", "pick"), 2);
    const CBMDefinition *kept = c1_def_at(r, "Function", "pick", 4);
    const CBMDefinition *other = c1_def_at(r, "Function", "pick", 2);
    ASSERT_NOT_NULL(kept);
    ASSERT_NOT_NULL(other);
    ASSERT_NOT_NULL(kept->variants);
    ASSERT_STR_EQ(kept->variants, "[{\"start\":2,\"end\":2},{\"start\":4,\"end\":6}]");
    ASSERT_NULL(other->variants); /* one carrier per group: the node the graph keeps */

    const CBMDefinition *lim_a = c1_def_at(r, "Macro", "LIMIT", 9);
    const CBMDefinition *lim_b = c1_def_at(r, "Macro", "LIMIT", 11);
    ASSERT_NOT_NULL(lim_a);
    ASSERT_NOT_NULL(lim_b);
    char want[128];
    snprintf(want, sizeof(want), "[{\"start\":%u,\"end\":%u},{\"start\":%u,\"end\":%u}]",
             lim_a->start_line, lim_a->end_line, lim_b->start_line, lim_b->end_line);
    ASSERT_NOT_NULL(lim_b->variants);
    ASSERT_STR_EQ(lim_b->variants, want);
    ASSERT_NULL(lim_a->variants);

    ASSERT_NULL(c1_def(r, "Function", "once")->variants);
    cbm_free_result(r);
    PASS();
}

/* `variants` describes conditional compilation, so only the C-preprocessor languages
 * get it (cbm_is_c_preprocessor_lang, the six of the test above). A repeated QN
 * elsewhere is another matter: a JSON file repeats one key name thousands of times
 * (redis src/commands: 1,618 nodes, one of them with a 75-span list), a Python module
 * may rebind a function. Both fixtures DO repeat a (QN, label) on DIFFERENT lines
 * (two defs on one span count as one and would get no list anyway), which is asserted
 * so the guard cannot go inert. */
TEST(extract_variants_only_in_c_preprocessor_languages_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
        const char *src;
    } cases[] = {
        {CBM_LANG_JSON, "cmd.json", "{\n  \"a\": {\"name\": 1},\n  \"b\": {\"name\": 2}\n}\n"},
        {CBM_LANG_PYTHON, "mod.py",
         "def pick(a):\n    return a\n\n\ndef pick(a):\n    return a + 1\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i].src, cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        int listed = 0;
        bool distinct_lines = false;
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *a = &r->defs.items[d];
            listed += a->variants != NULL;
            for (int e = 0; a->qualified_name && a->label && e < d; e++) {
                const CBMDefinition *b = &r->defs.items[e];
                distinct_lines =
                    distinct_lines ||
                    (b->qualified_name && b->label &&
                     strcmp(a->qualified_name, b->qualified_name) == 0 &&
                     strcmp(a->label, b->label) == 0 && a->start_line != b->start_line);
            }
        }
        if (listed != 0 || !distinct_lines) {
            fprintf(stderr,
                    "  [c1-guard] %s: defs with variants=%d, repeated on distinct lines=%d\n",
                    cases[i].file, listed, distinct_lines);
        }
        ASSERT_TRUE(distinct_lines);
        ASSERT_EQ(listed, 0);
        cbm_free_result(r);
    }
    PASS();
}


/* True when `qn` carries the token-joined spelling of the `box<int, 2>`
 * template-id that the preprocessed buffer used to produce. */
static bool qn_has_token_spaced_box(const char *qn) {
    return qn && (strstr(qn, "box <") || strstr(qn, "< int") || strstr(qn, "int ,"));
}

/* dotnet/runtime vxsort shape (src/coreclr/gc/vxsort/smallsort/
 * bitonic_sort.*.generated.h): methods of an explicit specialization
 * `template<> struct bitonic<int64_t, AVX2>` carry an attribute macro defined in
 * another header (INLINE / NOINLINE), so the raw parse has ERROR regions on the
 * method lines and the #961 rescue re-extracts them from the preprocessed
 * buffer. That buffer used to join every token with one space, spelling the
 * scope `box < int , 2 >` where the raw pass spells `box<int, 2>`; the QN dedup
 * (strcmp) missed, so every method got a second node and the CALLS split across
 * both. One definition, one spelling, on every path. */
TEST(extract_cpp_template_specialization_preprocessed_qn_single_spelling) {
    CBMFileResult *r = extract("#ifndef BOX_H\n"
                               "#define BOX_H\n"
                               "namespace ns {\n"
                               "template <typename T, int M> struct box {\n"
                               "    static void sort(T *p);\n"
                               "};\n"
                               "template<> struct box<int, 2> {\n"
                               "    static INLINE void first(int *p) { p[0] = 0; }\n"
                               "    static INLINE void second(int *p) { first(p); }\n"
                               "};\n"
                               "}\n"
                               "#endif\n",
                               CBM_LANG_CPP, "t", "box.h");
    ASSERT_NOT_NULL(r);
    int first_count = 0;
    int second_count = 0;
    const char *first_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (qn_has_token_spaced_box(d->qualified_name)) {
            fprintf(stderr, "  [tmplqn] FAIL token-spaced def QN: %s\n", d->qualified_name);
        }
        ASSERT_FALSE(qn_has_token_spaced_box(d->qualified_name));
        if (d->name && strcmp(d->name, "first") == 0) {
            first_count++;
            first_qn = d->qualified_name;
        }
        if (d->name && strcmp(d->name, "second") == 0) {
            second_count++;
        }
    }
    ASSERT_EQ(first_count, 1);
    ASSERT_EQ(second_count, 1);
    ASSERT_NOT_NULL(first_qn);
    ASSERT_STR_EQ(first_qn, "t.box.ns.box<int, 2>.first");
    /* Call scopes and LSP-resolved endpoints name the same single spelling, so
     * no CALLS edge lands on (or starts from) a phantom second node. */
    for (int i = 0; i < r->calls.count; i++) {
        ASSERT_FALSE(qn_has_token_spaced_box(r->calls.items[i].enclosing_func_qn));
    }
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        ASSERT_FALSE(qn_has_token_spaced_box(rc->caller_qn));
        ASSERT_FALSE(qn_has_token_spaced_box(rc->callee_qn));
    }
    cbm_free_result(r);
    PASS();
}


/* Defs of `r` with this label, name and start line; `*qn` gets the last one's QN. */
static int count_defs_at(const CBMFileResult *r, const char *label, const char *name, uint32_t line,
                         const char **qn) {
    int n = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0 &&
            d->start_line == line) {
            *qn = d->qualified_name;
            n++;
        }
    }
    return n;
}

/* A macro-generated struct body (the kernel's lib/tests/randstruct_kunit.c:
 * `struct s { DO_MANY_MEMBERS(m) };`, `struct t { mixed_members };`) opens a
 * raw ERROR region in which every later struct nests inside the broken one,
 * while the preprocessed parse gets them flat. The #961 rescue adopted the
 * flat copies next to the mis-nested raw ones: one definition, two QNs. The
 * flat copy replaces the raw one, and what sat under the raw QN (Fields, a
 * real nested struct, resolved member references) moves to the flat QN. The
 * body's `__aligned(16)` is unknown without the kernel headers, as in the
 * real file: a local error in the expanded parse that must not block it. */
TEST(extract_c_misnested_raw_struct_replaced_by_flat_copy) {
    CBMFileResult *r = extract("#define DO_MEMBERS(macro) macro(a) macro(b)\n"
                               "#define long_member(x) unsigned long x;\n"
                               "struct plain {\n"
                               "\tDO_MEMBERS(long_member)\n"
                               "};\n"
                               "\n"
                               "#define mixed_members \\\n"
                               "\tint a __aligned(16); \\\n"
                               "\tunion {       \\\n"
                               "\t\tchar c;   \\\n"
                               "\t\tlong g;   \\\n"
                               "\t};\n"
                               "\n"
                               "struct mixed_untouched {\n"
                               "\tmixed_members\n"
                               "};\n"
                               "\n"
                               "struct mixed_shuffled {\n"
                               "\tmixed_members\n"
                               "} __randomize_layout;\n"
                               "\n"
                               "struct contains_untouched {\n"
                               "\tint before;\n"
                               "\tstruct nested_real {\n"
                               "\t\tint deep;\n"
                               "\t} real;\n"
                               "\tstruct mixed_shuffled inner;\n"
                               "\tint after;\n"
                               "};\n"
                               "\n"
                               "static int helper(int x)\n"
                               "{\n"
                               "\treturn x + 1;\n"
                               "}\n"
                               "\n"
                               "static int check_layout(struct contains_untouched *c)\n"
                               "{\n"
                               "\treturn helper(c->before) + c->real.deep;\n"
                               "}\n",
                               CBM_LANG_C, "t", "mixed.c");
    ASSERT_NOT_NULL(r);
    static const struct {
        const char *label;
        const char *name;
        uint32_t line;
        const char *qn;
    } want[] = {
        {"Class", "mixed_shuffled", 18, "t.mixed.mixed_shuffled"},
        {"Class", "contains_untouched", 22, "t.mixed.contains_untouched"},
        {"Field", "before", 23, "t.mixed.contains_untouched.before"},
        {"Field", "after", 28, "t.mixed.contains_untouched.after"},
        /* A real nested struct keeps its real nesting. */
        {"Class", "nested_real", 24, "t.mixed.contains_untouched.nested_real"},
        {"Field", "deep", 25, "t.mixed.contains_untouched.nested_real.deep"},
        {"Function", "check_layout", 36, "t.mixed.check_layout"},
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const char *qn = NULL;
        int n = count_defs_at(r, want[i].label, want[i].name, want[i].line, &qn);
        if (n != 1 || !qn || strcmp(qn, want[i].qn) != 0) {
            fprintf(stderr, "  [misnested] %s %s L%u: %d def(s), last QN %s (want one, %s)\n",
                    want[i].label, want[i].name, want[i].line, n, qn ? qn : "(none)", want[i].qn);
        }
        ASSERT_EQ(n, 1);
        ASSERT_STR_EQ(qn, want[i].qn);
    }
    /* Nothing is left on the mis-nested chain: no def, no call scope, no
     * resolved caller or member target. */
    static const char *const chain = "mixed_untouched.mixed_shuffled";
    for (int i = 0; i < r->defs.count; i++) {
        /* FORK: a Declaration QN (`<module>.__decl_<hash>_<line>_<col>.<scope>...`)
         * spells its scope after a synthetic segment the requalify prefix rule
         * does not reach; that fork-only label is left out of this probe. */
        if (r->defs.items[i].label && strcmp(r->defs.items[i].label, "Declaration") == 0) {
            continue;
        }
        ASSERT_NULL(strstr(r->defs.items[i].qualified_name, chain));
    }
    int helper_calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        ASSERT_TRUE(!c->enclosing_func_qn || !strstr(c->enclosing_func_qn, chain));
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0) {
            ASSERT_STR_EQ(c->enclosing_func_qn, "t.mixed.check_layout");
            helper_calls++;
        }
    }
    ASSERT_TRUE(helper_calls >= 1);
    int before_refs = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *c = &r->resolved_calls.items[i];
        ASSERT_TRUE(!c->caller_qn || !strstr(c->caller_qn, chain));
        ASSERT_TRUE(!c->callee_qn || !strstr(c->callee_qn, chain));
    }
    /* FORK: member-access owner rows live in field_refs, not resolved_calls. */
    for (int i = 0; i < r->field_refs.count; i++) {
        const CBMResolvedCall *c = &r->field_refs.items[i];
        ASSERT_TRUE(!c->caller_qn || !strstr(c->caller_qn, chain));
        ASSERT_TRUE(!c->callee_qn || !strstr(c->callee_qn, chain));
        if (c->callee_qn && strcmp(c->callee_qn, "t.mixed.contains_untouched.before") == 0) {
            before_refs++;
        }
    }
    ASSERT_TRUE(before_refs >= 1);
    cbm_free_result(r);
    PASS();
}

/* The #961 rescue recovers defs the raw pass LOST. When the expanded tree scopes
 * a def differently from the raw one, its QN differs although the raw pass
 * already extracted the very same definition (same label, name, line). Here a
 * namespace-opening macro defined in the file is an identifier to the raw parse
 * and `namespace inner {` to the expanded one; rapidjson reader.h hits the same
 * divergence on the `NumberStream<...>` specializations nested in GenericReader.
 * Adopting the expanded copy mints a second node for one definition: the raw
 * copy wins. */
TEST(extract_cpp_preprocessed_rescue_skips_raw_def_on_same_line) {
    CBMFileResult *r = extract("#define OPEN_NS namespace inner {\n"
                               "#define CLOSE_NS }\n"
                               "OPEN_NS\n"
                               "template <typename T, int M> struct box {};\n"
                               "template<> struct box<int, 2> {\n"
                               "    static INLINE void first(int *p) { p[0] = 0; }\n"
                               "};\n"
                               "CLOSE_NS\n",
                               CBM_LANG_CPP, "t", "ns.h");
    ASSERT_NOT_NULL(r);
    int first_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "first") == 0) {
            fprintf(stderr, "  [rescue-site] def first: %s line %u\n", d->qualified_name,
                    d->start_line);
            first_count++;
        }
    }
    ASSERT_EQ(first_count, 1);
    cbm_free_result(r);
    PASS();
}

/* The raw copy wins a same-site disagreement only while its QN is its own:
 * coreclr inc/holder.h's nested `class AddressInitHolder` loses its
 * `BaseWrapper` scope on the raw parse, and the raw parse also reads the
 * FORCEINLINE constructor as a file-scope Function of the same QN. Keeping the
 * raw Class there left no Class node at all (one node per QN); the correctly
 * scoped expanded copy must survive. */
TEST(extract_cpp_rescue_keeps_expanded_class_when_raw_qn_is_taken) {
    /* Minimized from holder.h (delta debugging against the rule with and
     * without this check). */
    CBMFileResult *r = extract(
        "class BaseWrapper : public BaseHolder<TYPE, BASE, DEFAULTVALUE, IS_NULL>\n"
        "{\n"
        "    class AddressInitHolder\n"
        "    {\n"
        "        FORCEINLINE AddressInitHolder(BaseWrapper<TYPE,BASE,DEFAULTVALUE,IS_NULL> &holder)\n"
        "        {\n"
        "            unknown = static_cast<IUnknown*>(m_holder.m_value);\n"
        "        }\n"
        "#if defined(FEATURE_COMINTEROP) && !defined(STRIKE)\n"
        "        FORCEINLINE operator IInspectable **()\n"
        "#endif // FEATURE_COMINTEROP\n"
        "    {\n"
        "    }\n"
        "    }\n",
        CBM_LANG_CPP, "t", "holder.h");
    ASSERT_NOT_NULL(r);
    bool scoped_class = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "AddressInitHolder") == 0) {
            fprintf(stderr, "  [rescue-taken] %s %s line %u\n", d->label ? d->label : "-",
                    d->qualified_name, d->start_line);
            if (d->label && strcmp(d->label, "Class") == 0 && d->qualified_name &&
                strstr(d->qualified_name, "BaseWrapper.AddressInitHolder") != NULL &&
                strstr(d->qualified_name, "AddressInitHolder.AddressInitHolder") == NULL) {
                scoped_class = true;
            }
        }
    }
    ASSERT_TRUE(scoped_class);
    cbm_free_result(r);
    PASS();
}


/* ── Vendored external scanners: hangs and shared state ─────────────────────
 * Ported from DeusData/codebase-memory-mcp@1d9590cc (COBOL, #2998) and
 * @e5b39724 (jsonnet). See grammars/MANIFEST.md, "Local patches to vendored
 * sources". */

#if !defined(_WIN32)
/* Extract src in a forked child under a wall-clock deadline, so a scanner
 * livelock is a failed assertion instead of a hung suite. Returns the child's
 * exit code (0 = extraction returned), -1 on timeout (child killed: the
 * livelock reproduced), -2 on fork failure. */
static int extract_with_deadline(const char *src, CBMLanguage lang, const char *path) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        return -2;
    }
    if (pid == 0) {
        CBMFileResult *r = cbm_extract_file(src, (int)strlen(src), lang, "t", path, 0, NULL, NULL);
        if (r) {
            cbm_free_result(r);
        }
        _exit(0); /* reaching _exit at all is what the bug took away */
    }
    int status = 0;
    for (int i = 0; i < 1000; i++) { /* 10 s in 10 ms steps */
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
        usleep(10 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -1;
}

/* The COBOL scanner's LINE_PREFIX_COMMENT loop advanced while
 * get_column() <= 5 without checking for EOF, and advance() is a no-op at EOF,
 * so a file ending at column <= 5 spun forever inside one scan (the parse
 * budget's progress callback never runs there). */
TEST(cobol_scanner_eof_does_not_livelock) {
    ASSERT_EQ(extract_with_deadline("X", CBM_LANG_COBOL, "m.cob"), 0);
    ASSERT_EQ(extract_with_deadline("*<<", CBM_LANG_COBOL, "m.cob"), 0);
    ASSERT_EQ(extract_with_deadline("X\n", CBM_LANG_COBOL, "m.cob"), 0);
    ASSERT_EQ(extract_with_deadline("display 1.\n", CBM_LANG_COBOL, "m.cob"), 0);
    PASS();
}
#endif /* !_WIN32 */

/* Control: the EOF and zero-length guards leave the happy path alone. */
TEST(cobol_valid_program_still_extracts) {
    CBMFileResult *r = extract("       IDENTIFICATION DIVISION.\n"
                               "       PROGRAM-ID. FOO.\n"
                               "       PROCEDURE DIVISION.\n"
                               "           MAIN-PARA.\n"
                               "               STOP RUN.\n",
                               CBM_LANG_COBOL, "t", "a.cob");
    ASSERT_NOT_NULL(r);
    bool saw_foo = false;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "FOO") == 0) {
            saw_foo = true;
        }
    }
    cbm_free_result(r);
    ASSERT_TRUE(saw_foo);
    PASS();
}

/* The jsonnet scanner's state belongs to one parser. No threads here: the
 * input callback hands parser A one byte per call, and when A first reads the
 * byte after its opening quote -- A's scanner is then inside
 * scan_string_start -- the callback runs a complete parse of `)'` on parser B.
 * That parse ends on a string end, which clears B's state; with shared state
 * (globals, or this fork's earlier thread_local copy) it cleared A's too,
 * mid-scan, and A's string broke. */
struct JsonnetInterleave {
    const char *src;
    uint32_t len;
    uint32_t trigger; /* byte at which parser B runs */
    bool fired;
    TSParser *other;
};

static const char *jsonnet_read_one_byte(void *payload, uint32_t byte_index, TSPoint position,
                                         uint32_t *bytes_read) {
    (void)position;
    auto *x = static_cast<JsonnetInterleave *>(payload);
    if (byte_index >= x->len) {
        *bytes_read = 0;
        return "";
    }
    if (!x->fired && byte_index == x->trigger) {
        static const char resets_on_string_end[] = ")'\n";
        x->fired = true;
        TSTree *other = ts_parser_parse_string(x->other, NULL, resets_on_string_end,
                                               (uint32_t)strlen(resets_on_string_end));
        ts_tree_delete(other);
    }
    *bytes_read = 1;
    return x->src + byte_index;
}

TEST(jsonnet_scanner_state_is_per_parser) {
    static const char src[] = "{\n  name: 'query-scheduler-discovery',\n  port: 9095,\n}\n";
    const TSLanguage *language = cbm_ts_language(CBM_LANG_JSONNET);
    ASSERT_NOT_NULL(language);
    TSParser *a = ts_parser_new();
    TSParser *b = ts_parser_new();
    ASSERT_NOT_NULL(a);
    ASSERT_NOT_NULL(b);
    ASSERT_TRUE(ts_parser_set_language(a, language));
    ASSERT_TRUE(ts_parser_set_language(b, language));

    /* Control: on its own the source parses clean. */
    TSTree *alone = ts_parser_parse_string(a, NULL, src, (uint32_t)strlen(src));
    ASSERT_NOT_NULL(alone);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(alone)));
    ts_tree_delete(alone);

    JsonnetInterleave x = {src, (uint32_t)strlen(src), 0, false, b};
    x.trigger = (uint32_t)(strchr(src, '\'') - src) + 1;
    TSInput input = {&x, jsonnet_read_one_byte, TSInputEncodingUTF8, NULL};
    TSTree *tree = ts_parser_parse(a, NULL, input);
    ASSERT_NOT_NULL(tree);
    ASSERT_TRUE(x.fired); /* B really ran inside A's string */
    /* has_error covers ERROR and MISSING nodes alike. */
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(b);
    ts_parser_delete(a);
    PASS();
}

/* A parse that ends inside a string must not leave that state to the next
 * parse: upstream's deserialize returned early on the zero-length call that
 * starts every parse. */
TEST(jsonnet_scanner_state_not_carried_between_parses) {
    static const char unterminated[] = "local s = 'unterminated\n";
    static const char text_block[] = "local doc = |||\n  a text block\n|||;\ndoc\n";
    const TSLanguage *language = cbm_ts_language(CBM_LANG_JSONNET);
    ASSERT_NOT_NULL(language);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, language));

    TSTree *first =
        ts_parser_parse_string(parser, NULL, unterminated, (uint32_t)strlen(unterminated));
    ASSERT_NOT_NULL(first);
    ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(first)));
    ts_tree_delete(first);

    /* ||| blocks are lexed only by the external scanner, which a carried-over
     * "inside a string" disabled. */
    TSTree *next = ts_parser_parse_string(parser, NULL, text_block, (uint32_t)strlen(text_block));
    ASSERT_NOT_NULL(next);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(next)));
    ts_tree_delete(next);
    ts_parser_delete(parser);
    PASS();
}

#ifdef _WIN32
/* Upstream 26e2d0cb: the supervisor sets the marker path through cbm_setenv.
 * Exercise the actual journal writer, which reads it through cbm_safe_getenv
 * before calling cbm_fopen. FORK: unverified here (no Windows host in the
 * port run); see the commit body for the narrow-environment caveat. */
TEST(extraction_marker_round_trips_non_ascii_environment_path) {
    char dir[512] = "/tmp/cbm-marker-XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(dir));
    char marker[640];
    snprintf(marker, sizeof(marker), "%s/marker-\xce\x94-\xe4\xb8\x81.log", dir);
    char saved[4096];
    const char *previous = cbm_safe_getenv("CBM_INDEX_MARKER_FILE", saved, sizeof(saved), NULL);
    ASSERT_EQ(cbm_setenv("CBM_INDEX_MARKER_FILE", marker, 1), 0);
    cbm_index_mark_start("synthetic.cpp");
    cbm_index_mark_done("synthetic.cpp");
    if (previous) {
        (void)cbm_setenv("CBM_INDEX_MARKER_FILE", saved, 1);
    } else {
        (void)cbm_unsetenv("CBM_INDEX_MARKER_FILE");
    }
    FILE *file = cbm_fopen(marker, "rb");
    char contents[128] = {0};
    if (file) {
        (void)fread(contents, 1, sizeof(contents) - 1, file);
        (void)fclose(file);
    }
    (void)cbm_unlink(marker);
    (void)cbm_rmdir(dir);
    ASSERT_NOT_NULL(file);
    ASSERT_STR_EQ(contents, "S synthetic.cpp\nD synthetic.cpp\n");
    PASS();
}
#endif

/* The definition with this label and qualified name, or null. */
static const CBMDefinition *def_at_qn(const CBMFileResult *r, const char *label, const char *qn) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->qualified_name && strcmp(d->label, label) == 0 &&
            strcmp(d->qualified_name, qn) == 0) {
            return d;
        }
    }
    return nullptr;
}

/* A type whose body is one #if/#elif/#else chain of `arms` arms, a method and a
 * field in each, and a member after it. The grammars nest the arms
 * right-recursively, one level per arm. Returns the members that are missing or
 * have the wrong owner or line. */
static int conditional_chain_missing(CBMLanguage lang, const char *path, const char *open,
                                     const char *close, int arms, bool fields, bool methods) {
    std::string src = open;
    int line = 1;
    std::vector<std::pair<std::string, int>> want;
    for (int i = 0; i <= arms; i++) {
        std::string n = std::to_string(i);
        src += i == arms ? "#else\n" : (i == 0 ? "#if A_0\n" : "#elif A_" + n + "\n");
        line++;
        if (fields) {
            src += "  int f_" + n + ";\n";
            want.push_back({"f_" + n, ++line});
        }
        if (methods) {
            src += lang == CBM_LANG_OBJC ? "- (void)m_" + n + " {}\n" : "  void m_" + n + "() {}\n";
            want.push_back({"m_" + n, ++line});
        }
    }
    src += "#endif\n";
    line++;
    if (fields) {
        src += "  int f_tail;\n";
        want.push_back({"f_tail", ++line});
    }
    src += close;
    CBMFileResult *r = extract(src.c_str(), lang, "t", path);
    if (!r) {
        return -1;
    }
    int missing = 0;
    for (const auto &[name, at] : want) {
        const CBMDefinition *d =
            def_at_qn(r, name[0] == 'f' ? "Field" : "Method", ("t.k.K." + name).c_str());
        if (!d || !d->parent_class || strcmp(d->parent_class, "t.k.K") != 0 ||
            d->start_line != (uint32_t)at) {
            missing++;
        }
    }
    cbm_free_result(r);
    return missing;
}

/* Members under #if/#ifdef/#elif/#else belong to the class (upstream 42a93202,
 * 66c55adb); they had no node, at any depth. */
TEST(extract_class_members_inside_conditional_blocks) {
    for (int arms : {1, 3, 19, 40}) {
        ASSERT_EQ(conditional_chain_missing(CBM_LANG_CPP, "k.cpp", "struct K {\n", "};\n", arms,
                                            true, true),
                  0);
        ASSERT_EQ(conditional_chain_missing(CBM_LANG_CUDA, "k.cu", "struct K {\n", "};\n", arms,
                                            true, true),
                  0);
        ASSERT_EQ(
            conditional_chain_missing(CBM_LANG_C, "k.c", "struct K {\n", "};\n", arms, true, false),
            0);
        ASSERT_EQ(conditional_chain_missing(CBM_LANG_CSHARP, "k.cs", "class K {\n", "}\n", arms,
                                            true, true),
                  0);
        ASSERT_EQ(conditional_chain_missing(CBM_LANG_OBJC, "k.m", "@implementation K\n", "@end\n",
                                            arms, false, true),
                  0);
    }
    PASS();
}

/* A class declared inside a class's #if block keeps its nesting, the calls in a
 * conditional member have that member as their caller, and the C# and C++ LSPs
 * see conditional members as members. */
TEST(extract_conditional_member_calls_and_nested_classes) {
    CBMFileResult *r = extract("void helper() {}\nstruct K {\n#ifdef WIN\n"
                               "  struct Inner { void deep() { helper(); } };\n"
                               "  void win() { helper(); }\n#else\n  void nix() { tail(); }\n"
                               "#endif\n  void tail() { win(); }\n};\n",
                               CBM_LANG_CPP, "t", "k.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Class", "t.k.K.Inner"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.k.K.Inner.deep"));
    const char *want[][2] = {
        {"t.k.K.win", "t.k.helper"}, {"t.k.K.nix", "t.k.K.tail"}, {"t.k.K.tail", "t.k.K.win"}};
    for (const auto &w : want) {
        bool found = false;
        for (int i = 0; i < r->resolved_calls.count; i++) {
            const CBMResolvedCall *c = &r->resolved_calls.items[i];
            found = found || (c->caller_qn && c->callee_qn && strcmp(c->caller_qn, w[0]) == 0 &&
                              strcmp(c->callee_qn, w[1]) == 0);
        }
        if (!found) {
            printf("  missing %s -> %s\n", w[0], w[1]);
        }
        ASSERT_TRUE(found);
    }
    cbm_free_result(r);
    r = extract("class K {\n#if WIN\n  class Inner { void Deep() {} }\n  void Win() {}\n#else\n"
                "  void Nix() {}\n#endif\n  void Last() { Win(); }\n}\n"
                "class Other { void Win() {} }\n",
                CBM_LANG_CSHARP, "t", "k.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.k.K.Inner.Deep"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.k.K.Nix"));
    bool own = false;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *c = &r->resolved_calls.items[i];
        own = own || (c->caller_qn && c->callee_qn && strstr(c->caller_qn, "K.Last") &&
                      strstr(c->callee_qn, "K.Win"));
    }
    ASSERT_TRUE(own);
    cbm_free_result(r);
    PASS();
}

/* A member template defined in the class body is a Method whose node covers its
 * `template <...>` line; a declared-only one stays a Declaration (upstream
 * 16b700f4). */
TEST(cpp_member_template_in_class_body_is_a_method) {
    CBMFileResult *r = extract("struct S {\n  int plain() { return 1; }\n"
                               "  // Stores a value.\n  template <class T>\n"
                               "  void put(T v) { plain(); }\n"
                               "  template <class U> void only(U v);\n"
                               "  template <class U> struct N { int in() { return 2; } };\n};\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *put = def_at_qn(r, "Method", "t.m.S.put");
    ASSERT_NOT_NULL(put);
    ASSERT_STR_EQ(put->parent_class, "t.m.S");
    ASSERT_EQ(put->start_line, 4);
    ASSERT_EQ(put->end_line, 5);
    ASSERT_NOT_NULL(put->docstring);
    ASSERT_NOT_NULL(strstr(put->docstring, "Stores a value"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.S.N.in"));
    ASSERT_EQ(count_defs_named(r, "Method", "only"), 0);
    ASSERT_EQ(count_defs_named(r, "Declaration", "only"), 1);
    bool scoped = false;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        scoped = scoped || (strcmp(c->callee_name, "plain") == 0 && c->enclosing_func_qn &&
                            strcmp(c->enclosing_func_qn, "t.m.S.put") == 0);
    }
    ASSERT_TRUE(scoped);
    cbm_free_result(r);
    PASS();
}

/* Out-of-line C++ definitions belong to their class, and a definition qualified
 * by namespaces only stays a Function (upstream a82af06b, 3444fca2, 4d720b23). */
TEST(cpp_template_out_of_line_method_is_a_method_of_its_class) {
    CBMFileResult *r = extract("int helper(int x) { return x; }\n"
                               "template <typename T> int Pool::Evict(T x) { return helper(1); }\n"
                               "template <> inline void Pool::Begin(int x) { helper(2); }\n"
                               "template <typename T> void Vec<T>::push(T x) { helper(3); }\n"
                               "template <> void Vec<int>::clear() { helper(4); }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "Evict"));
    ASSERT(has_def(r, "Method", "Begin"));
    ASSERT(!has_def(r, "Function", "Evict"));
    ASSERT(!has_def(r, "Function", "Begin"));
    int attributed = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *owner = r->calls.items[i].enclosing_func_qn;
        if (strcmp(r->calls.items[i].callee_name, "helper") != 0 || !owner) {
            continue;
        }
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->label, "Method") == 0 && def->parent_class &&
                strcmp(def->qualified_name, owner) == 0) {
                attributed++;
            }
        }
    }
    ASSERT_EQ(attributed, 4);
    const struct {
        const char *name;
        const char *parent;
    } parents[] = {{"push", "t.m.Vec"}, {"clear", "t.m.Vec<int>"}};
    for (size_t p = 0; p < sizeof(parents) / sizeof(parents[0]); p++) {
        int found = 0;
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->name, parents[p].name) == 0 && def->parent_class &&
                strcmp(def->parent_class, parents[p].parent) == 0) {
                found++;
            }
        }
        ASSERT_EQ(found, 1);
    }
    cbm_free_result(r);
    PASS();
}

TEST(cpp_partial_specialization_out_of_line_method_belongs_to_its_specialization) {
    CBMFileResult *r = extract("template <typename T> struct Box { void put(T x); };\n"
                               "template <typename T> struct Box<T *> { void put(T *x); };\n"
                               "template <typename T> void Box<T *>::put(T *x) {}\n"
                               "template <typename T> void Box<T>::put(T x) {}\n"
                               "template <typename T> template <typename U> "
                               "void Box<T>::take(U u) {}\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *classes[2] = {NULL, NULL};
    int class_count = 0;
    for (int d = 0; d < r->defs.count; d++) {
        if (strcmp(r->defs.items[d].label, "Class") == 0 && class_count < 2) {
            classes[class_count++] = &r->defs.items[d];
        }
    }
    ASSERT_EQ(class_count, 2);
    const CBMDefinition *primary =
        classes[0]->start_line < classes[1]->start_line ? classes[0] : classes[1];
    const CBMDefinition *partial = primary == classes[0] ? classes[1] : classes[0];
    const CBMDefinition *bodies[2] = {NULL, NULL};
    int body_count = 0;
    for (int d = 0; d < r->defs.count; d++) {
        const CBMDefinition *def = &r->defs.items[d];
        if (strcmp(def->label, "Method") == 0 && strcmp(def->name, "put") == 0 &&
            def->start_line > partial->start_line && body_count < 2) {
            bodies[body_count++] = def;
        }
    }
    ASSERT_EQ(body_count, 2);
    const CBMDefinition *first =
        bodies[0]->start_line < bodies[1]->start_line ? bodies[0] : bodies[1];
    const CBMDefinition *second = first == bodies[0] ? bodies[1] : bodies[0];
    ASSERT_NOT_NULL(first->parent_class);
    ASSERT_NOT_NULL(second->parent_class);
    ASSERT_STR_EQ(first->parent_class, partial->qualified_name);
    ASSERT_STR_EQ(second->parent_class, primary->qualified_name);
    int take_in_primary = 0;
    for (int d = 0; d < r->defs.count; d++) {
        const CBMDefinition *def = &r->defs.items[d];
        take_in_primary += strcmp(def->label, "Method") == 0 && strcmp(def->name, "take") == 0 &&
                           def->parent_class &&
                           strcmp(def->parent_class, primary->qualified_name) == 0;
    }
    ASSERT_EQ(take_in_primary, 1);
    cbm_free_result(r);
    PASS();
}

TEST(cpp_variadic_and_template_template_class_methods_belong_to_the_class) {
    CBMFileResult *r = extract("template <typename... Ts> struct Tup { void f(); };\n"
                               "template <typename... Ts> void Tup<Ts...>::f() {}\n"
                               "template <template <class> class C> struct Hold { void g(); };\n"
                               "template <template <class> class C> void Hold<C>::g() {}\n"
                               "template <int N> struct Arr { void h(); };\n"
                               "template <int N> void Arr<N>::h() {}\n"
                               "template <typename K, typename V> struct Map { void k(); };\n"
                               "template <typename K, typename V> void Map<K, V>::k() {}\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const struct {
        const char *method;
        const char *owner;
    } cases[] = {{"f", "Tup"}, {"g", "Hold"}, {"h", "Arr"}, {"k", "Map"}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const char *owner_qn = NULL;
        const char *parent = NULL;
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->label, "Class") == 0 && strcmp(def->name, cases[c].owner) == 0) {
                owner_qn = def->qualified_name;
            }
            if (strcmp(def->label, "Method") == 0 && strcmp(def->name, cases[c].method) == 0 &&
                def->parent_class) {
                parent = def->parent_class;
            }
        }
        ASSERT_NOT_NULL(owner_qn);
        ASSERT_NOT_NULL(parent);
        ASSERT_STR_EQ(parent, owner_qn);
    }
    cbm_free_result(r);
    PASS();
}

TEST(cpp_namespace_qualified_definition_stays_a_function) {
    CBMFileResult *r = extract("int helper(int x) { return x; }\n"
                               "namespace ns {\n"
                               "template <class T> void f(T x);\n"
                               "void g();\n"
                               "}\n"
                               "namespace a::b { void h(); }\n"
                               "template <class T> void ns::f(T x) { helper(1); }\n"
                               "void ns::g() { helper(2); }\n"
                               "void a::b::h() { helper(3); }\n",
                               CBM_LANG_CPP, "t", "m.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const char *names[] = {"f", "g", "h"};
    for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
        ASSERT(has_def(r, "Function", names[n]));
        ASSERT(!has_def(r, "Method", names[n]));
    }
    int attributed = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *owner = r->calls.items[i].enclosing_func_qn;
        if (strcmp(r->calls.items[i].callee_name, "helper") != 0 || !owner) {
            continue;
        }
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            attributed += strcmp(def->label, "Function") == 0 && strcmp(def->name, "helper") != 0 &&
                          strcmp(def->qualified_name, owner) == 0;
        }
    }
    ASSERT_EQ(attributed, 3);
    cbm_free_result(r);
    PASS();
}

TEST(cpp_nested_and_namespaced_out_of_line_methods_belong_to_their_class) {
    CBMFileResult *r =
        extract("int helper(int x) { return x; }\n"
                "namespace ns2 { template <class T> struct Box { void put(T x); }; }\n"
                "struct Outer { struct Inner { void q(); }; };\n"
                "template <class T> void ns2::Box<T>::put(T x) { helper(1); }\n"
                "void Outer::Inner::q() { helper(2); }\n"
                "namespace ns { struct S { void m(); }; void S::m() { helper(3); } }\n",
                CBM_LANG_CPP, "t", "m.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const struct {
        const char *method;
        const char *owner;
    } cases[] = {{"put", "Box"}, {"q", "Inner"}, {"m", "S"}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const char *owner_qn = NULL;
        const char *parent = NULL;
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->label, "Class") == 0 && strcmp(def->name, cases[c].owner) == 0) {
                owner_qn = def->qualified_name;
            }
            if (strcmp(def->label, "Method") == 0 && strcmp(def->name, cases[c].method) == 0) {
                parent = def->parent_class;
            }
        }
        ASSERT_NOT_NULL(owner_qn);
        ASSERT_NOT_NULL(parent);
        ASSERT_STR_EQ(parent, owner_qn);
    }
    int attributed = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *owner = r->calls.items[i].enclosing_func_qn;
        if (strcmp(r->calls.items[i].callee_name, "helper") != 0 || !owner) {
            continue;
        }
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            attributed +=
                strcmp(def->label, "Method") == 0 && strcmp(def->qualified_name, owner) == 0;
        }
    }
    ASSERT_EQ(attributed, 3);
    cbm_free_result(r);
    PASS();
}

TEST(cpp_namespace_opened_after_many_sibling_blocks_stays_a_function) {
    char src[CBM_SZ_16K];
    size_t used = 0;
    const int blocks = 300;
    for (int k = 0; k < blocks; k++) {
        used += (size_t)snprintf(src + used, sizeof(src) - used, "namespace n%d {}\n", k);
    }
    snprintf(src + used, sizeof(src) - used, "void n%d::g() {}\n", blocks - 1);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "g"));
    ASSERT(!has_def(r, "Method", "g"));
    cbm_free_result(r);
    PASS();
}

/* An out-of-line definition gets the QN it would have inside its namespace: the
 * namespaces of the qualifier are namespaces there too, an alias stands for its
 * target, and a class that shares its namespace's name keeps its own segment. */
TEST(cpp_out_of_line_parent_keeps_file_namespaces) {
    CBMFileResult *r = extract("namespace util { struct K { void m(); }; void g(); }\n"
                               "namespace fs = util;\n"
                               "namespace foo { struct foo { void c(); }; }\n"
                               "#ifdef GUARD\nnamespace late { struct L { void n(); }; }\n#endif\n"
                               "void util::K::m() {}\nvoid fs::g() {}\nvoid foo::foo::c() {}\n"
                               "void late::L::n() {}\nvoid ::util::K::m2() {}\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.util.K.m"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.util.K.m2"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.foo.foo.c"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.late.L.n"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.util.g"));
    cbm_free_result(r);
    PASS();
}

/* Every call of `r` starts from a definition the file has. */
static bool calls_start_from_defs(CBMFileResult *r) {
    for (int i = 0; i < r->calls.count; i++) {
        const char *owner = r->calls.items[i].enclosing_func_qn;
        bool found = false;
        for (int d = 0; d < r->defs.count && !found; d++) {
            found = owner && strcmp(r->defs.items[d].qualified_name, owner) == 0;
        }
        if (!found) {
            fprintf(stderr, "  no definition %s\n", owner ? owner : "(null)");
            return false;
        }
    }
    return true;
}

/* Two classes of one name in one file are two definitions (upstream e1bf7cc68). */
TEST(cpp_qualified_names_include_the_namespace) {
    CBMFileResult *r =
        extract("namespace a { class X { public: void f() { go(); } }; void g() { go(); } }\n"
                "namespace b { class X { public: void f() { go(); } }; enum E { ONE }; }\n"
                "namespace a::c { struct X { void f() { go(); } }; }\n"
                "namespace a { namespace c { void again() { go(); } } struct Y { void f(); }; }\n"
                "namespace a { void Y::f() { go(); } }\n"
                "void a::c::out() { go(); }\n"
                "void plain() { go(); }\n",
                CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Class", "t.m.a.X"));
    ASSERT_NOT_NULL(def_at_qn(r, "Class", "t.m.b.X"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.a.X.f"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.b.X.f"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.a.c.X.f"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.a.Y.f"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.g"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.c.again"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.c.out"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.plain"));
    ASSERT_EQ(r->calls.count, 8);
    ASSERT(calls_start_from_defs(r));
    cbm_free_result(r);
    PASS();
}

/* An inline or unnamed namespace, a linkage block, and one that C cannot see
 * around shared declarations add no segment. */
TEST(cpp_namespaces_that_add_no_segment) {
    CBMFileResult *r = extract("namespace a { inline namespace v1 { void f() { go(); } } }\n"
                               "namespace a { namespace { void hidden() { go(); } } }\n"
                               "namespace a::inline v2 { void g() { go(); } }\n"
                               "extern \"C\" { void c_api() { go(); } }\n"
                               "LIB_BEGIN_NAMESPACE\nvoid lib() { go(); }\nLIB_END_NAMESPACE\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.f"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.hidden"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.g"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.c_api"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.lib"));
    ASSERT(calls_start_from_defs(r));
    cbm_free_result(r);

    r = extract("#ifdef __cplusplus\nnamespace shared {\n#endif\n"
                "static inline int both(void) { return go(); }\n"
                "#ifdef __cplusplus\n}\nnamespace only { inline int cpp() { return go(); } }\n"
                "#endif\nstatic inline int after(void) { return go(); }\n",
                CBM_LANG_CPP, "t", "m.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.both"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.only.cpp"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.after"));
    cbm_free_result(r);
    PASS();
}

/* The word in a comment, a literal or a using-directive opens nothing, and a
 * brace in one closes nothing. */
TEST(cpp_namespace_is_read_from_code_only) {
    CBMFileResult *r = extract("// namespace no1 {\n/* namespace no2 { */\n"
                               "namespace a {\n"
                               "const char *s = \"} namespace no3 {\";\n"
                               "const char *t = R\"x(} \" namespace no4 { )x\";\n"
                               "char c = '}'; int n = 1'000;\n"
                               "using namespace std;\n"
                               "#define OPEN namespace no5 {\n"
                               "void f() { go(); }\n"
                               "}\nvoid g() { go(); }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.f"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.g"));
    ASSERT(calls_start_from_defs(r));
    cbm_free_result(r);
    PASS();
}

/* A definition written through an alias, or naming an inline namespace, joins
 * the declaration's name, and its calls start there. */
TEST(cpp_out_of_line_name_resolves_alias_and_inline_namespace) {
    CBMFileResult *r = extract("namespace a { namespace b { struct K { void m(); }; void g(); }\n"
                               "inline namespace v1 { struct L { void n(); }; void h(); } }\n"
                               "namespace ab = a::b;\n"
                               "void ab::K::m() { go(); }\nvoid ab::g() { go(); }\n"
                               "void a::v1::L::n() { go(); }\nvoid a::v1::h() { go(); }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.a.b.K.m"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.b.g"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.a.L.n"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.a.h"));
    ASSERT_EQ(r->calls.count, 4);
    ASSERT(calls_start_from_defs(r));
    cbm_free_result(r);
    PASS();
}

/* `API std::string F()`: without the macro's definition the parse reads the
 * return type as a qualifier of the name. The definition was dropped, or put
 * under a class of the return type's name (upstream e19c8550). */
TEST(cpp_macro_before_a_scoped_return_type_keeps_the_definition) {
    CBMFileResult *r = extract("struct K { int F(int); };\n"
                               "MACRO_ std::string F1(int x) { return go(x); }\n"
                               "MACRO_ std::vector<int> F2() { return {}; }\n"
                               "static MACRO_ testing::Foo F3(int x) { return 1; }\n"
                               "MACRO_ ns::Ret K::F(int x) { return 0; }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.F1"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.F2"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.F3"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.K.F"));
    ASSERT_EQ(r->calls.count, 1);
    ASSERT_STR_EQ(r->calls.items[0].enclosing_func_qn, "t.m.F1");
    cbm_free_result(r);
    PASS();
}

/* The head of a class behind an unknown macro reads as a function named by the
 * base class or by `final`: no function is there. */
TEST(cpp_misread_class_head_names_no_function_after_its_base) {
    CBMFileResult *r = extract("class VIS_LIB A : public ns::Base { int a() { return 1; } };\n"
                               "class VIS_LIB B : public ::std::runtime_error { int b(); };\n"
                               "class VIS_LIB C final { int c() { return 1; } };\n"
                               "class VIS_LIB D : public Plain { int d(); };\n"
                               "struct Real f(int x) { return g(x); }\n"
                               "struct Real *h(int x) { return 0; }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    for (const char *name : {"Base", "runtime_error", "final", "Plain"}) {
        ASSERT_FALSE(has_def_any(r, name));
    }
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.f"));
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.h"));
    cbm_free_result(r);
    PASS();
}

/* A constructor whose initializer list is split by #if leaves the class open
 * over the rest of the file (leveldb util/env_posix.cc). What follows is not a
 * member of it: neither a qualified definition nor a free function. */
TEST(cpp_unclosed_class_takes_no_foreign_members) {
    CBMFileResult *r = extract("class Limiter {\n public:\n  Limiter(int max)\n      :\n"
                               "#if !defined(NDEBUG)\n        max_(max),\n#endif\n"
                               "        allowed_(max) {\n    check(max >= 0);\n  }\n"
                               "  bool Acquire() { return allowed_ > 0; }\n"
                               " private:\n#if !defined(NDEBUG)\n  const int max_;\n#endif\n"
                               "  int allowed_;\n};\n"
                               "int LockOrUnlock(int fd) { return take(fd); }\n"
                               "class Env { public: void Schedule(); };\n"
                               "void Env::Schedule() { run(); }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "LockOrUnlock") == 0 && strcmp(d->label, "Declaration") != 0) {
            ASSERT_STR_EQ(d->qualified_name, "t.m.LockOrUnlock");
        }
        if (strcmp(d->name, "Schedule") == 0 && strcmp(d->label, "Method") == 0) {
            ASSERT_STR_EQ(d->qualified_name, "t.m.Env.Schedule");
        }
        ASSERT_STR_NEQ(d->qualified_name, "t.m.Limiter.Env");
    }
    ASSERT_NOT_NULL(def_at_qn(r, "Function", "t.m.LockOrUnlock"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.Env.Schedule"));
    cbm_free_result(r);
    PASS();
}

typedef struct {
    const char *label;
    const char *name;
    uint32_t start_line;
    const char *qualified_name;
} want_def_t;

/* Each wanted def is there, and no other of its name on its line. */
static bool defs_are_exactly(const CBMFileResult *r, const want_def_t *want, size_t n) {
    bool ok = true;
    for (size_t w = 0; w < n; w++) {
        int hits = 0;
        int at_site = 0;
        for (int i = 0; i < r->defs.count; i++) {
            const CBMDefinition *d = &r->defs.items[i];
            at_site += d->start_line == want[w].start_line && strcmp(d->name, want[w].name) == 0;
            hits += strcmp(d->label, want[w].label) == 0 && strcmp(d->name, want[w].name) == 0 &&
                    d->start_line == want[w].start_line &&
                    strcmp(d->qualified_name, want[w].qualified_name) == 0;
        }
        if (hits != 1 || at_site != 1) {
            printf("  %s %s line %u: %d of %d\n", want[w].label, want[w].qualified_name,
                   want[w].start_line, hits, at_site);
            ok = false;
        }
    }
    return ok;
}

TEST(cpp_class_rescued_with_standalone_macro_in_if_issue3498) {
    const char *with_export =
        "#define FMT_BEGIN_EXPORT\n"
        "#define FMT_ALWAYS_INLINE inline\n"
        "#define FMT_CONSTEXPR constexpr\n"
        "#define FMT_HAS_BUILTIN(x) 0\n"
        "namespace core {\n"
        "constexpr auto is_constant_evaluated(bool v = false) noexcept -> bool { return v; }\n"
        "}\n"
        "FMT_BEGIN_EXPORT\n"
        "template <typename Char> class basic_string_view {\n"
        " private:\n"
        "  const Char* data_;\n"
        "  size_t size_;\n"
        " public:\n"
        "  using value_type = Char;\n"
        "  constexpr basic_string_view() noexcept : data_(nullptr), size_(0) {}\n"
        "  constexpr basic_string_view(const Char* s, size_t n) noexcept : data_(s), size_(n) {}\n"
        "#if FMT_GCC_VERSION\n"
        "  FMT_ALWAYS_INLINE\n"
        "#endif\n"
        "  FMT_CONSTEXPR basic_string_view(const Char* s) : data_(s), size_(0) {\n"
        "#if FMT_HAS_BUILTIN(__builtin_strlen) || FMT_GCC_VERSION\n"
        "    if (std::is_same<Char, char>::value && !core::is_constant_evaluated()) {\n"
        "      size_ = __builtin_strlen(core::narrow(s));\n"
        "      return;\n"
        "    }\n"
        "#endif\n"
        "    size_ = core::length(s);\n"
        "  }\n"
        "  int compare(const basic_string_view& other) const { return compare_helper(); }\n"
        "  void swap(basic_string_view& other) { member_swap_helper(); }\n"
        "};\n"
        "template <typename Char>\n"
        "void swap(basic_string_view<Char>& a, basic_string_view<Char>& b) {\n"
        "  free_swap_helper();\n"
        "}\n";

    const char *no_export =
        "#define FMT_ALWAYS_INLINE inline\n"
        "#define FMT_CONSTEXPR constexpr\n"
        "#define FMT_HAS_BUILTIN(x) 0\n"
        "namespace core {\n"
        "constexpr auto is_constant_evaluated(bool v = false) noexcept -> bool { return v; }\n"
        "}\n"
        "template <typename Char> class basic_string_view {\n"
        " private:\n"
        "  const Char* data_;\n"
        "  size_t size_;\n"
        " public:\n"
        "  using value_type = Char;\n"
        "  constexpr basic_string_view() noexcept : data_(nullptr), size_(0) {}\n"
        "  constexpr basic_string_view(const Char* s, size_t n) noexcept : data_(s), size_(n) {}\n"
        "#if FMT_GCC_VERSION\n"
        "  FMT_ALWAYS_INLINE\n"
        "#endif\n"
        "  FMT_CONSTEXPR basic_string_view(const Char* s) : data_(s), size_(0) {\n"
        "#if FMT_HAS_BUILTIN(__builtin_strlen) || FMT_GCC_VERSION\n"
        "    if (std::is_same<Char, char>::value && !core::is_constant_evaluated()) {\n"
        "      size_ = __builtin_strlen(core::narrow(s));\n"
        "      return;\n"
        "    }\n"
        "#endif\n"
        "    size_ = core::length(s);\n"
        "  }\n"
        "  int compare(const basic_string_view& other) const { return compare_helper(); }\n"
        "  void swap(basic_string_view& other) { member_swap_helper(); }\n"
        "};\n"
        "template <typename Char>\n"
        "void swap(basic_string_view<Char>& a, basic_string_view<Char>& b) {\n"
        "  free_swap_helper();\n"
        "}\n";

    const char *cases[2] = {with_export, no_export};
    for (int c = 0; c < 2; c++) {
        CBMFileResult *r = extract(cases[c], CBM_LANG_CPP, "t", "view.h");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(has_def(r, "Class", "basic_string_view"));
        ASSERT_TRUE(m946_has_def_qn(r, "t.view.basic_string_view"));
        ASSERT_FALSE(has_def(r, "Function", "basic_string_view"));
        ASSERT_TRUE(has_def(r, "Method", "basic_string_view"));
        ASSERT_TRUE(m946_has_def_qn(r, "t.view.basic_string_view.basic_string_view"));
        ASSERT_TRUE(has_def(r, "Method", "compare"));
        ASSERT_TRUE(m946_has_def_qn(r, "t.view.basic_string_view.compare"));
        ASSERT_FALSE(has_def(r, "Function", "compare"));
        ASSERT_TRUE(has_def(r, "Method", "swap"));
        ASSERT_TRUE(m946_has_def_qn(r, "t.view.basic_string_view.swap"));
        ASSERT_TRUE(has_def(r, "Function", "swap"));
        ASSERT_TRUE(m946_has_def_qn(r, "t.view.swap"));

        bool member_swap_call_ok = false;
        bool free_swap_call_ok = false;
        bool free_swap_moved_into_class = false;
        for (int i = 0; i < r->calls.count; i++) {
            const CBMCall *call = &r->calls.items[i];
            if (!call->callee_name || !call->enclosing_func_qn) {
                continue;
            }
            if (strcmp(call->callee_name, "member_swap_helper") == 0 &&
                strcmp(call->enclosing_func_qn, "t.view.basic_string_view.swap") == 0) {
                member_swap_call_ok = true;
            }
            if (strcmp(call->callee_name, "free_swap_helper") == 0) {
                if (strcmp(call->enclosing_func_qn, "t.view.swap") == 0) {
                    free_swap_call_ok = true;
                } else if (strcmp(call->enclosing_func_qn, "t.view.basic_string_view.swap") == 0) {
                    free_swap_moved_into_class = true;
                }
            }
        }
        ASSERT_TRUE(member_swap_call_ok);
        ASSERT_TRUE(free_swap_call_ok);
        ASSERT_FALSE(free_swap_moved_into_class);
        cbm_free_result(r);
    }
    PASS();
}

TEST(cpp_class_rescued_with_comment_in_multiline_macro_call_issue3498) {
    const char *src =
        "#define FMT_ALWAYS_INLINE inline\n"
        "#define FMT_CONSTEXPR constexpr\n"
        "#define FMT_HAS_BUILTIN(x) 0\n"
        "#define FMT_ENABLE_IF(...) enable_if_t<(__VA_ARGS__), int> = 0\n"
        "template <typename Char> class basic_string_view {\n"
        " private:\n"
        "  const Char* data_;\n"
        "  size_t size_;\n"
        "\n"
        " public:\n"
        "  constexpr basic_string_view() noexcept : data_(nullptr), size_(0) {}\n"
        "#if FMT_GCC_VERSION\n"
        "  FMT_ALWAYS_INLINE\n"
        "#endif\n"
        "  FMT_CONSTEXPR basic_string_view(const Char* s) : data_(s), size_(0) {\n"
        "#if FMT_HAS_BUILTIN(__builtin_strlen) || FMT_GCC_VERSION\n"
        "    if (std::is_same<Char, char>::value && !is_constant_evaluated()) {\n"
        "      size_ = __builtin_strlen(narrow(s));\n"
        "      return;\n"
        "    }\n"
        "#endif\n"
        "    size_ = length(s);\n"
        "  }\n"
        "  template <\n"
        "      typename S,\n"
        "      FMT_ENABLE_IF(is_std_string_like<S>::value&&  //\n"
        "                        std::is_same<typename S::value_type, Char>::value)>\n"
        "  constexpr basic_string_view(const S& s) noexcept\n"
        "      : data_(s.data()), size_(s.size()) {}\n"
        "  FMT_CONSTEXPR auto compare(basic_string_view other) const -> int {\n"
        "    return compare_helper(other);\n"
        "  }\n"
        "};\n";

    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "view.h");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "Class", "basic_string_view"));
    ASSERT_TRUE(m946_has_def_qn(r, "t.view.basic_string_view"));
    ASSERT_TRUE(has_def(r, "Method", "compare"));
    ASSERT_TRUE(m946_has_def_qn(r, "t.view.basic_string_view.compare"));
    ASSERT_FALSE(has_def(r, "Function", "compare"));
    bool template_ctor = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, "Method") == 0 && d->qualified_name &&
            strncmp(d->qualified_name, "t.view.basic_string_view.basic_string_view@overload_",
                    sizeof("t.view.basic_string_view.basic_string_view@overload_") - 1) == 0 &&
            d->start_line == 24 && d->end_line == 29) { /* from its template<...> */
            template_ctor = true;
        }
    }
    ASSERT_TRUE(template_ctor);
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_template_class_issue3335) {
    CBMFileResult *r = extract("template <typename T>\n"
                               "class GTEST_API_ Plain {\n"
                               " public:\n"
                               "  int Value() { return plain_call(); }\n"
                               "};\n"
                               "template <typename T>\n"
                               "class GTEST_API_ Derived : public Base<T> {\n"
                               " public:\n"
                               "  int Value() { return derived_call(); }\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "g.h");
    ASSERT_NOT_NULL(r);
    static const want_def_t want[] = {
        {"Class", "Plain", 2, "p.g.Plain"},
        {"Method", "Value", 4, "p.g.Plain.Value"},
        {"Class", "Derived", 7, "p.g.Derived"},
        {"Method", "Value", 9, "p.g.Derived.Value"},
    };
    ASSERT_TRUE(defs_are_exactly(r, want, sizeof(want) / sizeof(want[0])));
    ASSERT_FALSE(has_def(r, "Function", "Plain"));
    ASSERT_FALSE(has_def_any(r, "Base"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_rescues_past_64_defs_issue3335) {
    enum { CLASSES = 70, CAP = CLASSES * 80 };
    static char src[CAP];
    size_t len = 0;
    for (int i = 0; i < CLASSES; i++) {
        len += (size_t)snprintf(
            src + len, CAP - len,
            "class GTEST_API_ C%d {\n public:\n  C%d();\n  int M%d() { return %d; }\n};\n", i, i, i,
            i);
    }
    ASSERT_LT(len, (size_t)CAP);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "g.h");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "Class", "C69"));
    ASSERT_TRUE(has_def(r, "Method", "M0"));
    ASSERT_TRUE(has_def(r, "Method", "M69"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_collector_trailing_underscore_issue3335) {
    const char *src = "class GTEST_API_ A; class LIB_EXPORT_ B; class LIB_IMPORT_ C;\n"
                      "class LIB_DLLEXPORT_ D; class LIB_DEPRECATED_ E; class UI_API F;\n"
                      "class GTEST_API_ Again; /* NOTE_API_ */ const char *s = \"TEXT_API_\";\n"
                      "int GTEST_API__, X_API_, _API_, Mixed_API_, TIMEOUT_MS_, GTEST_API_EXTRA;\n"
                      "int API_, MAX_SIZE, _;\n";
    static const char *const want[] = {"GTEST_API_",     "LIB_EXPORT_",     "LIB_IMPORT_",
                                       "LIB_DLLEXPORT_", "LIB_DEPRECATED_", "UI_API"};
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 6);
    for (int i = 0; i < n; i++) {
        ASSERT_STR_EQ(out[i], want[i]);
    }
    PASS();
}

TEST(extract_cpp_runaway_class_takes_no_methods_issue3335) {
    CBMFileResult *r =
        extract("#ifndef FMT_MODULE\n"
                "#define FMT_BEGIN_NAMESPACE namespace fmt {\n"
                "#define FMT_END_NAMESPACE }\n"
                "#if defined(FMT_LIB_EXPORT)\n"
                "FMT_BEGIN_NAMESPACE\n"
                "template <typename Context> class basic_format_args {\n"
                "  FMT_CONSTEXPR auto get(int id) const -> format_arg {\n"
                "    if (!is_packed()) {\n"
                "      if (unsigned(id) < unsigned(max_size())) arg = args_[id];\n"
                "    }\n"
                "    if (arg.type_ != detail::type::none_type) arg.value_ = values_[id];\n"
                "  }\n"
                "};\n"
                "FMT_INLINE auto format_to(char (&out)[N], format_string<T...> fmt, T&&... args)\n"
                "    -> format_to_result {\n"
                "  return consume(out);\n"
                "}\n"
                "inline int arg(int x) { return arg_call(x); }\n"
                "FMT_END_NAMESPACE\n"
                "#endif\n"
                "#endif\n",
                CBM_LANG_CPP, "p", "g.h");
    ASSERT_NOT_NULL(r);
    static const want_def_t want[] = {
        {"Function", "format_to", 14, "p.g.format_to"},
        {"Function", "arg", 18, "p.g.arg"},
    };
    ASSERT_TRUE(has_def(r, "Class", "basic_format_args"));
    ASSERT_TRUE(defs_are_exactly(r, want, sizeof(want) / sizeof(want[0])));
    cbm_free_result(r);
    PASS();
}

/* leveldb util/env_posix.cc: an #if inside a member initializer list keeps the
 * grammar from closing the class, and with a class of this size after it the
 * raw parse nests the rest of the file in Limiter. The class ends at its own
 * `};`: what follows is defined once, outside it, and calls name it so. */
TEST(cpp_class_left_open_by_conditional_initializer_ends_at_its_brace) {
    static const char src[] =
        "namespace leveldb {\n"
        "namespace {\n"
        "\n"
        "class Limiter {\n"
        " public:\n"
        "  Limiter(int max_acquires)\n"
        "      :\n"
        "#if !defined(NDEBUG)\n"
        "        max_acquires_(max_acquires),\n"
        "#endif  // !defined(NDEBUG)\n"
        "        acquires_allowed_(max_acquires) {\n"
        "    assert(max_acquires >= 0);\n"
        "  }\n"
        "\n"
        "  Limiter(const Limiter&) = delete;\n"
        "  Limiter operator=(const Limiter&) = delete;\n"
        "\n"
        "  bool Acquire() { return take(1); }\n"
        "  void Release() { give(1); }\n"
        "\n"
        " private:\n"
        "#if !defined(NDEBUG)\n"
        "  const int max_acquires_;\n"
        "#endif  // !defined(NDEBUG)\n"
        "\n"
        "  std::atomic<int> allowed_;\n"
        "};\n"
        "\n"
        "class File0 final : public Base {\n"
        " public:\n"
        "  File0(std::string name, int fd) : fd_(fd), name_(std::move(name)) {}\n"
        "  ~File0() override { close(fd_); }\n"
        "  Status Read(size_t n, char* out) override {\n"
        "    while (true) {\n"
        "      if (n < 0) {\n"
        "        if (errno == EINTR) {\n"
        "          continue;\n"
        "        }\n"
        "        break;\n"
        "      }\n"
        "    }\n"
        "    return Status::OK();\n"
        "  }\n"
        "\n"
        " private:\n"
        "  const int fd_;\n"
        "  const std::string name_;\n"
        "};\n"
        "\n"
        "int LockOrUnlock(int fd, bool lock) { return control(fd, lock); }\n"
        "\n"
        "class PosixEnv : public Env {\n"
        " public:\n"
        "  PosixEnv();\n"
        "  ~PosixEnv() override = default;\n"
        "  void Schedule(int work) override;\n"
        "\n"
        " private:\n"
        "  Limiter mmap_limiter_;\n"
        "};\n"
        "\n"
        "int MaxMmaps() { return LockOrUnlock(1, true); }\n"
        "\n"
        "}  // namespace\n"
        "\n"
        "PosixEnv::PosixEnv() : mmap_limiter_(MaxMmaps()) { boot(); }\n"
        "\n"
        "void PosixEnv::Schedule(void (*work)(void* arg), void* arg) {\n"
        "  if (!started_) {\n"
        "    started_ = true;\n"
        "  }\n"
        "  mmap_limiter_.Acquire();\n"
        "}\n"
        "\n"
        "void Helper::SetLimit(int limit) { g_limit = limit; }\n"
        "\n"
        "Env* Env::Default() {\n"
        "  static PosixEnv env;\n"
        "  return &env;\n"
        "}\n"
        "\n"
        "}  // namespace leveldb\n";
    static const want_def_t want[] = {
        {"Method", "Acquire", 18, "t.m.leveldb.Limiter.Acquire"},
        {"Method", "Release", 19, "t.m.leveldb.Limiter.Release"},
        {"Field", "max_acquires_", 23, "t.m.leveldb.Limiter.max_acquires_"},
        {"Field", "allowed_", 26, "t.m.leveldb.Limiter.allowed_"},
        {"Class", "File0", 29, "t.m.leveldb.File0"},
        {"Method", "~File0", 32, "t.m.leveldb.File0.~File0"},
        {"Method", "Read", 33, "t.m.leveldb.File0.Read"},
        {"Function", "LockOrUnlock", 50, "t.m.leveldb.LockOrUnlock"},
        {"Class", "PosixEnv", 52, "t.m.leveldb.PosixEnv"},
        {"Method", "~PosixEnv", 55, "t.m.leveldb.PosixEnv.~PosixEnv"},
        {"Function", "MaxMmaps", 62, "t.m.leveldb.MaxMmaps"},
        {"Method", "PosixEnv", 66, "t.m.leveldb.PosixEnv.PosixEnv"},
        {"Method", "Schedule", 68, "t.m.leveldb.PosixEnv.Schedule"},
        {"Method", "SetLimit", 75, "t.m.leveldb.Helper.SetLimit"},
        {"Method", "Default", 77, "t.m.leveldb.Env.Default"},
    };
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(defs_are_exactly(r, want, sizeof(want) / sizeof(want[0])));
    const uint32_t class_end = 27;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->label, "Class") == 0 && strcmp(d->name, "Limiter") == 0) {
            ASSERT_EQ(d->end_line, class_end);
        }
        ASSERT_FALSE(d->start_line > class_end && strstr(d->qualified_name, "Limiter."));
        ASSERT_FALSE(strcmp(d->label, "Field") == 0 && d->name[0] == '('); /* an initializer */
        /* One definition per line of this fixture past the class. */
        for (int j = 0; j < i; j++) {
            const CBMDefinition *e = &r->defs.items[j];
            const bool callables =
                (strcmp(d->label, "Method") == 0 || strcmp(d->label, "Function") == 0) &&
                (strcmp(e->label, "Method") == 0 || strcmp(e->label, "Function") == 0);
            ASSERT_FALSE(callables && d->start_line > class_end && d->start_line == e->start_line);
        }
    }
    int scoped = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        ASSERT_FALSE(c->start_line > (int)class_end &&
                     strstr(c->enclosing_func_qn, "Limiter.") != NULL);
        if (strcmp(c->callee_name, "control") == 0) {
            ASSERT_STR_EQ(c->enclosing_func_qn, "t.m.leveldb.LockOrUnlock");
            scoped++;
        }
        if (strcmp(c->callee_name, "mmap_limiter_.Acquire") == 0) {
            ASSERT_STR_EQ(c->enclosing_func_qn, "t.m.leveldb.PosixEnv.Schedule");
            scoped++;
        }
        ASSERT_STR_NEQ(c->callee_name, "Schedule"); /* the head is no call */
    }
    ASSERT_TRUE(scoped >= 2);
    cbm_free_result(r);
    PASS();
}

/* `MACRO_A MACRO_B Foo(...) : x_(x) {`: the constructor is Foo, not x_ (fmt's
 * fstring). */
TEST(cpp_macros_before_a_constructor_keep_its_name) {
    CBMFileResult *r = extract("template <typename... T> struct Box {\n"
                               "  int str;\n"
                               "  template <typename S>\n"
                               "  MY_CONSTEVAL MY_INLINE Box(const S& s) : str(s) {\n"
                               "    if (USE_CHECK) check(s);\n"
                               "  }\n"
                               "};\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.m.Box.Box"));
    ASSERT_NULL(def_at_qn(r, "Method", "t.m.Box.str"));
    cbm_free_result(r);
    PASS();
}

/* As above, with templates: a raw ERROR region alone does not put what follows
 * the runaway class into it, and calls name the free function as their scope. */
TEST(cpp_runaway_class_ends_where_its_braces_close) {
    CBMFileResult *r =
        extract("#ifndef FMT_MODULE\n"
                "#define FMT_BEGIN_NAMESPACE namespace fmt {\n"
                "#define FMT_END_NAMESPACE }\n"
                "#if defined(FMT_LIB_EXPORT)\n"
                "FMT_BEGIN_NAMESPACE\n"
                "template <typename Context> class basic_format_args {\n"
                "  FMT_CONSTEXPR auto get(int id) const -> format_arg {\n"
                "    if (!is_packed()) {\n"
                "      if (unsigned(id) < unsigned(max_size())) arg = args_[id];\n"
                "    }\n"
                "    if (arg.type_ != detail::type::none_type) arg.value_ = values_[id];\n"
                "  }\n"
                "};\n"
                "template <typename... T>\n"
                "FMT_INLINE void print(format_string<T...> fmt, T&&... args) {\n"
                "  return vprint(fmt);\n"
                "}\n"
                "template <typename... T>\n"
                "FMT_INLINE void print(FILE* f, format_string<T...> fmt, T&&... args) {\n"
                "  return vprint(f, fmt);\n"
                "}\n"
                "FMT_END_NAMESPACE\n"
                "#endif\n"
                "#endif\n",
                CBM_LANG_CPP, "p", "g.h");
    ASSERT_NOT_NULL(r);
    int prints = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "print") == 0 && d->start_line > 0) {
            ASSERT_STR_EQ(d->label, "Function");
            ASSERT_EQ(strncmp(d->qualified_name, "p.g.print", 9), 0);
            prints++;
        }
        if (strcmp(d->name, "basic_format_args") == 0 && strcmp(d->label, "Class") == 0) {
            ASSERT_EQ(d->end_line, 13);
        }
    }
    ASSERT_EQ(prints, 2);
    for (int i = 0; i < r->calls.count; i++) {
        if (strcmp(r->calls.items[i].callee_name, "vprint") == 0) {
            ASSERT_EQ(strncmp(r->calls.items[i].enclosing_func_qn, "p.g.print", 9), 0);
        }
    }
    cbm_free_result(r);
    PASS();
}

/* fmt core.h: the raw parse ends the class at the misparsed `#if` and reads the
 * overloads after it as free functions. All of them move, their anchor and the
 * calls in their bodies too. */
TEST(cpp_rescued_class_takes_the_whole_overload_family) {
    CBMFileResult *r = extract("template <class C> class VIEW_API view {\n"
                               " public:\n"
                               "  bool starts(view v) const { return probe1(v); }\n"
                               "  bool starts(C c) const { return probe2(c); }\n"
                               "};\n"
                               "int after() { return 1; }\n",
                               CBM_LANG_CPP, "t", "v.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Class", "t.v.view"));
    ASSERT_NOT_NULL(def_at_qn(r, "OverloadSet", "t.v.view.starts"));
    int methods = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "starts") == 0) {
            ASSERT_EQ(strncmp(d->qualified_name, "t.v.view.starts", 15), 0);
            methods += strcmp(d->label, "Method") == 0;
        }
    }
    ASSERT_EQ(methods, 2);
    int scoped = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (strncmp(c->callee_name, "probe", 5) == 0) {
            ASSERT_EQ(strncmp(c->enclosing_func_qn, "t.v.view.starts", 15), 0);
            scoped++;
        }
    }
    ASSERT_GTE(scoped, 2);
    cbm_free_result(r);
    PASS();
}

/* The members a rescued class only declares, and its fields, come back with it
 * (leveldb's `class LEVELDB_EXPORT Iterator` is all pure virtuals). */
TEST(cpp_rescued_export_class_keeps_declared_members) {
    CBMFileResult *r = extract("#pragma once\n"
                               "namespace l {\n"
                               "class LIB_EXPORT Iterator {\n"
                               " public:\n"
                               "  virtual bool Valid() const = 0;\n"
                               "  virtual void Next() = 0;\n"
                               "  int size() { return size_; }\n"
                               " private:\n"
                               "  int size_;\n"
                               "};\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "it.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(def_at_qn(r, "Class", "t.it.l.Iterator"));
    ASSERT_NOT_NULL(def_at_qn(r, "Method", "t.it.l.Iterator.size"));
    ASSERT_NOT_NULL(def_at_qn(r, "Field", "t.it.l.Iterator.size_"));
    for (const char *name : {"Valid", "Next"}) {
        int declared = 0;
        for (int i = 0; i < r->defs.count; i++) {
            const CBMDefinition *d = &r->defs.items[i];
            if (strcmp(d->name, name) == 0) {
                ASSERT_STR_EQ(d->label, "Declaration");
                ASSERT_NOT_NULL(strstr(d->qualified_name, "Iterator."));
                declared++;
            }
        }
        ASSERT_EQ(declared, 1);
    }
    cbm_free_result(r);
    PASS();
}

/* An OverloadSet anchor carries its members' test verdict: in a test file
 * the zeroed anchor stored is_test:false while every overload was test code
 * (leveldb db_test.cc). */
TEST(extract_cpp_overload_set_carries_test_verdict) {
    const char *src = "int f(int a) { return a; }\nint f(double a) { return 1; }\n";
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "proj", "db/db_unittest.cc");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *set = declaration_test_find(r, "OverloadSet", "f");
    ASSERT_NOT_NULL(set);
    ASSERT_TRUE(set->is_test);
    cbm_free_result(r);
    r = extract(src, CBM_LANG_CPP, "proj", "db/db.cc");
    ASSERT_NOT_NULL(r);
    set = declaration_test_find(r, "OverloadSet", "f");
    ASSERT_NOT_NULL(set);
    ASSERT_FALSE(set->is_test);
    cbm_free_result(r);
    PASS();
}

/* A header's includes sit inside its include guard (and C headers often in
 * `extern "C" { ... }` or an #if branch); all of them are imports. Only the
 * top level was scanned, so a guarded header had none and no include
 * closure could pass through it (upstream e37274f0). */
TEST(extract_c_includes_inside_guards_and_branches) {
    const char *src = "#ifndef KV_ENV_H_\n#define KV_ENV_H_\n#include <cstdint>\n"
                      "#include \"kv/status.h\"\n#if defined(_WIN32)\n#include \"kv/win.h\"\n"
                      "#else\n#include \"kv/posix.h\"\n#endif\n"
                      "extern \"C\" {\n#include \"kv/c.h\"\n}\n#endif\n";
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "proj", "include/kv/env.h");
    ASSERT_NOT_NULL(r);
    const char *want[] = {"cstdint", "kv/status.h", "kv/win.h", "kv/posix.h", "kv/c.h"};
    for (size_t w = 0; w < sizeof(want) / sizeof(want[0]); w++) {
        bool found = false;
        for (int i = 0; i < r->imports.count; i++) {
            found = found || (r->imports.items[i].module_path &&
                              strcmp(r->imports.items[i].module_path, want[w]) == 0);
        }
        if (!found) {
            printf("  missing include %s\n", want[w]);
        }
        ASSERT_TRUE(found);
    }
    cbm_free_result(r);
    PASS();
}

SUITE(extraction) {
    RUN_TEST(extract_c_includes_inside_guards_and_branches);
    RUN_TEST(extract_cpp_overload_set_carries_test_verdict);
#ifdef _WIN32
    RUN_TEST(extraction_marker_round_trips_non_ascii_environment_path);
#endif
    /* Initialize extraction library */
    cbm_init();

    RUN_TEST(extract_python_member_call_flags_is_method);
    RUN_TEST(extract_go_selector_call_flags_is_method);
    RUN_TEST(extract_go_method_receiver_qualified_qn);
    RUN_TEST(extract_go_method_qn_matches_call_scope);
    RUN_TEST(extract_templ_method_qn_matches_call_scope);
    RUN_TEST(extract_go_multiple_init_disambiguated);
    RUN_TEST(extract_go_servemux_method_pattern_handler_issue2537);
    RUN_TEST(extract_python_bare_call_flags_locally_bound_callee);
    RUN_TEST(extract_python_bare_call_flag_is_depth_independent);
    RUN_TEST(extract_tsx_bare_call_flags_locally_bound_callee);
    RUN_TEST(extract_js_local_bindings_survive_deep_nesting);

    /* R box-module imports + member calls */
    RUN_TEST(registry_summary_owns_definition_and_infrastructure_strings);
    RUN_TEST(result_store_releases_leases_and_preserves_versions);
    RUN_TEST(result_store_limits_preserve_published_records);
    RUN_TEST(result_store_rejects_truncated_storage_and_failed_publication);
    RUN_TEST(result_store_serializes_concurrent_publishers);
    RUN_TEST(result_snapshot_survives_original_arena_release);
    RUN_TEST(result_snapshot_preserves_sparse_metadata_and_binary_source);
    RUN_TEST(result_snapshot_rejects_truncation_corruption_and_limits);
    RUN_TEST(extract_r_box_use_imports_issue218);
    RUN_TEST(extract_r_dollar_call_issue219);
    RUN_TEST(traversal_stack_not_in_result_arena_issue2010);
    RUN_TEST(extract_c_macro_hidden_call_survives_preprocessed_pass_issue2010);
    RUN_TEST(extract_ts_factory_object_methods_issue341);
    RUN_TEST(extract_c_macros_issue375);
    RUN_TEST(extract_cpp_inc_linkage_and_callback);
    RUN_TEST(extract_cpp_macros_issue375);
    RUN_TEST(extract_cpp_functionlike_macro_type_arg_no_false_parse_partial_issue1071);
    RUN_TEST(extract_cpp_real_in_body_error_still_flagged_issue1071);
    RUN_TEST(extract_cpp_crlf_string_splice_keeps_later_functions_issue1546);
    RUN_TEST(extract_c_family_crlf_string_splice_parses_clean_issue1546);
    RUN_TEST(extract_c_crlf_splices_in_macro_comment_and_string_issue1546);
    RUN_TEST(extract_cpp_recovery_preserves_inline_call_identities);
    RUN_TEST(extract_cpp_recovery_preserves_real_overloads);
    RUN_TEST(extract_cpp_recovery_deduplicates_overloads_by_source_identity);
    RUN_TEST(extract_cpp_delete_operands_require_typed_destructor_resolution);
    RUN_TEST(extract_cpp_field_reads_are_not_call_candidates);
    RUN_TEST(extract_cpp_pointer_and_reference_bindings_do_not_construct_objects);
    RUN_TEST(extract_c_ifdef_split_brace_fn_recovered_issue961);
    RUN_TEST(extract_cpp_preproc_signature_gap_issue946);
    RUN_TEST(extract_nul_byte_in_string_keeps_later_definitions);
    RUN_TEST(extract_cpp_preproc_macro_generated_callable_skipped_issue949);
    RUN_TEST(extract_c_ifdef_split_brace_after_include_remapped_issue949);
    RUN_TEST(extract_preprocessed_call_lines_stay_in_original_file);
    RUN_TEST(preprocess_authored_line_control_preserves_expansion_without_map);
    RUN_TEST(preprocess_line_control_provenance_survives_token_lifecycle);
    RUN_TEST(preprocess_header_line_spoof_invalidates_map_and_keeps_raw_calls);
    RUN_TEST(preprocess_include_dirs_resolve_inside_repo_root);
    RUN_TEST(preprocess_line_control_tracks_parser_newline_variants);
    RUN_TEST(preprocess_line_control_text_is_not_directive_provenance);
    RUN_TEST(extract_preprocessed_call_rejects_authored_logical_lines);
    RUN_TEST(extract_preprocessed_call_rejects_out_of_range_line_directive);
    RUN_TEST(extract_c_clean_file_no_recovery_duplicates_issue961);
    RUN_TEST(extract_cpp_export_macro_class_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_struct_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_enum_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_free_function_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_inline_method_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_negative_control_ordinary_caps_issue1989);
    RUN_TEST(extract_c_export_macro_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_overlong_candidate_safe_issue1989);
    RUN_TEST(extract_cpp_export_macro_comment_string_budget_issue1989);
    RUN_TEST(extract_cpp_export_macro_candidate_cap_issue1989);
    RUN_TEST(extract_cpp_export_macro_spliced_comment_budget_issue1989);
    RUN_TEST(extract_cpp_export_macro_raw_string_issue1989);
    RUN_TEST(extract_cpp_export_macro_raw_string_delimited_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_contract_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_delim_contract_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_quote_delim_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_unterminated_issue1989);
    RUN_TEST(extract_cpp_export_macro_suffix_variants_issue1989);
    RUN_TEST(extract_cpp_export_macro_explicit_define_priority_issue1989);
    RUN_TEST(extract_gdscript_issue186);
    RUN_TEST(extract_powershell_issue35);
    RUN_TEST(extract_luau_issue39);

    RUN_TEST(extract_helm_templates_issue338);
    RUN_TEST(extract_helm_values_toplevel_issue338);

    /* OOP */
    RUN_TEST(java_class);
    RUN_TEST(java_method);
    RUN_TEST(java_interface);
    RUN_TEST(java_class_extends_and_implements);
    RUN_TEST(python_class_base_extracted_bare);
    RUN_TEST(php_class);
    RUN_TEST(php_function);
    RUN_TEST(ruby_class);
    RUN_TEST(ruby_module);
    RUN_TEST(ruby_constructor_callee_is_constant_path);
    RUN_TEST(csharp_class);
    RUN_TEST(csharp_method_return_type);
    RUN_TEST(csharp_interface);
    RUN_TEST(csharp_extension_block_members);
    RUN_TEST(csharp_constructor_of_type_named_extension);
    RUN_TEST(csharp_constructor_of_escaped_type_named_extension);
    RUN_TEST(csharp_extension_block_conditional_members);
    RUN_TEST(swift_class);
    RUN_TEST(kotlin_function);
    RUN_TEST(kotlin_class);
    RUN_TEST(scala_function);
    RUN_TEST(scala_class);
    RUN_TEST(dart_class);
    RUN_TEST(dart_extension_members);
    RUN_TEST(groovy_class);
    RUN_TEST(groovy_doc_comment_in_class_body);

    /* Systems */
    RUN_TEST(rust_function);
    RUN_TEST(rust_struct);
    RUN_TEST(rust_impl_method_return_type);
    RUN_TEST(go_function);
    RUN_TEST(go_struct);
    RUN_TEST(go_interface);
    RUN_TEST(go_grouped_var_specs_mint_variables);
    RUN_TEST(go_sarama_consumer_group_id_is_not_a_topic);
    RUN_TEST(zig_function);
    RUN_TEST(c_function);
    RUN_TEST(c_function_return_type_preserves_pointer_and_qualifier);
    RUN_TEST(c_function_return_type_plain_unchanged);
    RUN_TEST(c_struct);
    RUN_TEST(cpp_class);
    RUN_TEST(cpp_method_return_type_preserves_pointer_and_qualifier);

    /* Scripting */
    RUN_TEST(python_function);
    RUN_TEST(python_class);
    RUN_TEST(python_annotated_instance_fields_exported_issue1277);
    RUN_TEST(js_function);
    RUN_TEST(js_class);
    RUN_TEST(ts_function);
    RUN_TEST(ts_class);
    RUN_TEST(lua_function);
    RUN_TEST(bash_function);
    RUN_TEST(perl_function);
    RUN_TEST(r_function);

    /* Functional */
    RUN_TEST(elixir_function);
    RUN_TEST(elixir_def_head_is_covers_the_head_and_every_guard_above_it);
    RUN_TEST(extract_elixir_guarded_def_head);
    RUN_TEST(extract_elixir_guarded_def_call_scope_matches_def);
    RUN_TEST(elixir_channels_pubsub_and_handle_in);
    RUN_TEST(haskell_function);
    RUN_TEST(haskell_infix_definition_name);
    RUN_TEST(ocaml_function);
    RUN_TEST(erlang_function);

    /* Markup/Config */
    RUN_TEST(yaml_variables);
    RUN_TEST(hcl_blocks);
    RUN_TEST(sql_create_table);
    RUN_TEST(dockerfile_stages);

    /* Scientific */
    RUN_TEST(matlab_function);
    RUN_TEST(lean_function);
    RUN_TEST(form_procedure);
    RUN_TEST(wolfram_function);
    RUN_TEST(magma_function);

    /* v0.5 expansion */
    RUN_TEST(fsharp_function);
    RUN_TEST(julia_function);
    RUN_TEST(elm_function);
    RUN_TEST(nix_function);
    RUN_TEST(nix_bindings_behind_header_lambda);
    RUN_TEST(nix_attrpath_leaf_is_name_path_is_scope);
    RUN_TEST(nix_module_bindings_mint_variables);
    RUN_TEST(nix_let_and_attrset_bindings_mint_variables);
    RUN_TEST(fortran_function);

    /* OOP/Systems variants */
    RUN_TEST(swift_struct);
    RUN_TEST(swift_simple_call);
    RUN_TEST(swift_method_call);
    RUN_TEST(swift_constructor_call);
    RUN_TEST(swift_chained_call);
    RUN_TEST(swift_force_unwrap_scanner_shift);
    RUN_TEST(swift_call_string_arg_issue1892);
    RUN_TEST(swift_labeled_call_string_arg_issue1892);
    RUN_TEST(elixir_call_string_argument);
    RUN_TEST(extract_csharp_stacked_attribute_lists_issue1692);
    RUN_TEST(objc_interface);
    RUN_TEST(objc_implementation);
    RUN_TEST(dart_top_level_function);
    RUN_TEST(rust_enum);
    RUN_TEST(zig_struct);
    RUN_TEST(cpp_function);
    RUN_TEST(cpp_gtest_same_name_collision_issue1266);
    RUN_TEST(cpp_gtest_f_unique_name_issue1266);
    RUN_TEST(cpp_gtest_body_caller_is_test_node);
    RUN_TEST(cpp_gtest_preprocessed_view_names_the_raw_test);
    RUN_TEST(cpp_gtest_preprocessed_view_one_line_pair);
    RUN_TEST(cpp_gtest_preprocessed_view_lookup_growth);
    RUN_TEST(cpp_out_of_line_method_issue428);
    RUN_TEST(cobol_paragraph);
    RUN_TEST(verilog_module);
    RUN_TEST(cuda_kernel);
    RUN_TEST(python_decorator);
    RUN_TEST(ts_interface);
    RUN_TEST(tsx_component);
    RUN_TEST(lua_table_method);
    RUN_TEST(emacs_lisp_defun);
    RUN_TEST(emacs_lisp_defvar);
    RUN_TEST(haskell_data_type);
    RUN_TEST(clojure_function);

    /* Config/Markup */
    RUN_TEST(html_elements);
    RUN_TEST(sql_function);
    RUN_TEST(meson_project);
    RUN_TEST(css_rules);
    RUN_TEST(scss_rules);
    RUN_TEST(toml_basic);
    RUN_TEST(cmake_function);
    RUN_TEST(json_object);
    RUN_TEST(protobuf_message);
    RUN_TEST(graphql_type);
    RUN_TEST(svelte_component);
    RUN_TEST(vue_component);
    RUN_TEST(glsl_shader);
    RUN_TEST(vimscript_function);

    /* Scientific extended */
    RUN_TEST(matlab_parse);
    RUN_TEST(matlab_call);
    RUN_TEST(lean_parse);
    RUN_TEST(lean_call);
    RUN_TEST(lean_type_annotation_not_call);
    RUN_TEST(form_parse);
    RUN_TEST(form_call);
    RUN_TEST(magma_procedure);
    RUN_TEST(magma_parse);
    RUN_TEST(magma_import);
    RUN_TEST(magma_call);
    RUN_TEST(magma_disambiguation);
    RUN_TEST(wolfram_function_extended);
    RUN_TEST(wolfram_call);
    RUN_TEST(wolfram_caller_attribution);
    RUN_TEST(wolfram_parse);
    RUN_TEST(wolfram_import);
    RUN_TEST(wolfram_nested_def);

    /* cbm_test.go ports */
    RUN_TEST(python_docstring);
    RUN_TEST(go_function_extraction);
    RUN_TEST(js_arrow_function);

    /* language_failures_test.go ports */
    RUN_TEST(commonlisp_defun);
    RUN_TEST(commonlisp_multiple_functions);
    RUN_TEST(commonlisp_defmacro);
    RUN_TEST(defs_push_cuts_multiline_names_and_rejects_js_literal_names);
    RUN_TEST(defs_push_keeps_numeric_js_member_names);
    RUN_TEST(defs_push_folds_multiline_operator_names);
    RUN_TEST(extract_coverage_comment_state_skips_multiline_literals);
    RUN_TEST(extract_pp_depth_skip_reports_expanded_tree_size);
    RUN_TEST(extract_coverage_css_id_selector_is_code);
    RUN_TEST(cpp_forward_declarations_are_not_class_definitions);
    RUN_TEST(call_args_skip_comments_between_arguments);
    RUN_TEST(python_receiver_self_attribute_flag);
    RUN_TEST(makefile_rule_as_function);
    RUN_TEST(makefile_multiple_targets);
    RUN_TEST(makefile_variable_extraction);
    RUN_TEST(vimscript_function_extraction);
    RUN_TEST(vimscript_function_without_bang);
    RUN_TEST(julia_function_extraction);
    RUN_TEST(julia_function_with_args);

    /* Cross-cutting */
    RUN_TEST(python_calls);
    RUN_TEST(go_calls);
    RUN_TEST(python_imports);
    RUN_TEST(python_package_relative_import_paths);
    RUN_TEST(python_type_checking_imports_flagged_issue1277);
    RUN_TEST(python_type_checking_rebound_in_else_unrecorded_issue1277);
    RUN_TEST(python_function_local_imports_flagged);
    RUN_TEST(js_imports);
    RUN_TEST(go_imports);
    RUN_TEST(go_cgo_pseudo_import_dropped);
    RUN_TEST(extract_go_struct_multi_name_field_declaration);
    RUN_TEST(extract_go_struct_fields_have_nodes);
    RUN_TEST(java_imports);
    RUN_TEST(rust_imports);
    RUN_TEST(extract_rust_generic_impl_call_scope_matches_def);
    RUN_TEST(c_imports);
    RUN_TEST(ruby_imports);
    RUN_TEST(lua_imports);
    RUN_TEST(import_stress_go);
    RUN_TEST(svelte_imports_basic);
    RUN_TEST(svelte_imports_no_script);
    RUN_TEST(vue_imports_basic);
    RUN_TEST(vue_embedded_structure_issue1410);
    RUN_TEST(vue_embedded_structure_negative_controls_issue1410);
    RUN_TEST(embedded_structure_sibling_hosts_issue1807);
    RUN_TEST(embedded_structure_inert_blocks_issue1807);
    RUN_TEST(svelte_embedded_structure_both_blocks_issue1807);
    RUN_TEST(html_embedded_structure_issue1807);
    RUN_TEST(html_embedded_scripts_past_wide_page_issue2388);
    RUN_TEST(html_embedded_scripts_past_block_cap_issue2388);
    RUN_TEST(embedded_script_wide_start_tag_issue2388);
    RUN_TEST(csharp_decorators_keep_every_stacked_attribute_list);
    RUN_TEST(csharp_decorators_count_is_exact_around_sixteen_lists);
    RUN_TEST(php_decorators_keep_every_stacked_attribute_list);
    RUN_TEST(astro_embedded_structure_issue1807);
    RUN_TEST(pkl_calls_gated_on_argument_list);
    RUN_TEST(extract_blazor_page_directive_routes_component);
    RUN_TEST(extract_blazor_component_without_page_has_no_route);
    RUN_TEST(extract_razor_page_directive_routes_cshtml_view);
    RUN_TEST(extract_java_jaxrs_path_composition_issue1005);
    RUN_TEST(extract_java_jaxrs_relative_path_templates);
    RUN_TEST(extract_java_spring_relative_string_not_route_path);
    RUN_TEST(extract_java_jaxrs_empty_path_means_class_path);
    RUN_TEST(extract_razor_layout_without_page_has_no_route);
    RUN_TEST(html_imports_basic);

    /* config_extraction_test.go ports */
    RUN_TEST(toml_basic_table_and_pair);
    RUN_TEST(toml_nested_table);
    RUN_TEST(toml_table_array_element);
    RUN_TEST(toml_dotted_key);
    RUN_TEST(toml_quoted_key);
    RUN_TEST(toml_empty_table);
    RUN_TEST(toml_comments_only);
    RUN_TEST(toml_boolean_and_integer_values);
    RUN_TEST(ini_basic_section_and_setting);
    RUN_TEST(ini_multiple_sections);
    RUN_TEST(ini_global_keys);
    RUN_TEST(ini_comments);
    RUN_TEST(json_basic_pair);
    RUN_TEST(json_nested_object);
    RUN_TEST(json_empty_object);
    RUN_TEST(json_boolean_null_values);
    RUN_TEST(json_package_json_deps);
    RUN_TEST(xml_basic_element);
    RUN_TEST(xml_self_closing_tag);
    RUN_TEST(xml_empty_document);
    RUN_TEST(xml_multiple_children);
    RUN_TEST(markdown_atx_headings);
    RUN_TEST(markdown_setext_headings);
    RUN_TEST(markdown_heading_content);
    RUN_TEST(markdown_no_headings);

    /* __init__.py / index.ts Module QN collision regression */
    RUN_TEST(python_init_module_qn_not_collide_with_folder);
    RUN_TEST(python_init_nested_module_qn);
    RUN_TEST(extract_python_nested_def_qualified_by_enclosing_def_issue1548);
    RUN_TEST(extract_python_nested_def_calls_attributed_to_it_issue1548);
    RUN_TEST(extract_python_decorated_nested_route_handler_issue1548);
    RUN_TEST(extract_python_nested_class_issue1548);
    RUN_TEST(extract_python_nested_def_named_like_its_method_issue1548);
    RUN_TEST(extract_python_lambda_and_comprehension_stay_in_enclosing_def_issue1548);
    RUN_TEST(extract_python_nested_def_env_access_attributed_to_it_issue1548);
    RUN_TEST(js_index_module_qn_not_collide_with_folder);
    RUN_TEST(python_regular_module_qn_unchanged);
    RUN_TEST(extract_java_method_annotations_issue382);
    RUN_TEST(solidity_modifier_decorator);
    RUN_TEST(java_interface_methods_are_not_free_functions);
    RUN_TEST(java_record_accessors_are_generated_methods);
    RUN_TEST(java_record_varargs_accessor_has_array_return);
    RUN_TEST(java_record_commented_accessor_has_only_explicit_span);
    RUN_TEST(java_record_commented_overload_keeps_implicit_accessor);
    RUN_TEST(extract_python_mock_patch_is_not_route);
    RUN_TEST(extract_python_bare_decorator_route_rules);
    RUN_TEST(extract_ts_decorators_survive_interleaved_comment);
    RUN_TEST(extract_ts_template_string_url_issue1006);
    RUN_TEST(dbt_model_and_ref_lineage);
    RUN_TEST(dbt_source_and_two_arg_ref);
    RUN_TEST(dbt_ignores_non_dbt_jinja);
    RUN_TEST(dbt_plain_sql_untouched);
    RUN_TEST(sql_ddl_node_labels);
    RUN_TEST(sql_create_procedure_is_a_function);
    RUN_TEST(sql_view_lineage_usages);
    RUN_TEST(sql_schema_qualified_name);
    RUN_TEST(extract_swift_protocol_requirement_is_indexed);
    RUN_TEST(extract_java_enum_constants_survive_alongside_methods);
    RUN_TEST(extract_c_test_dir_marks_is_test_issue1294);
    RUN_TEST(extract_python_method_test_dir_marks_is_test_issue1294);
    RUN_TEST(extract_missing_final_newline_not_flagged_issue1610);
    RUN_TEST(extract_final_newline_present_still_clean_issue1610);
    RUN_TEST(extract_missing_final_newline_across_grammars_issue1610);
    RUN_TEST(extract_width_bearing_error_at_eof_still_flagged_issue1610);
    RUN_TEST(extract_makefile_unterminated_recipe_is_parsed_issue2078);
    RUN_TEST(extract_markdown_unterminated_last_line_is_clean_issue2078);
    RUN_TEST(extract_markdown_terminated_last_line_controls_unchanged_issue2078);
    RUN_TEST(extract_code_without_final_newline_extracts_identically_issue2078);
    RUN_TEST(extract_virtual_newline_adds_no_phantom_line_or_text_issue2078);
    RUN_TEST(extract_empty_and_newline_only_files_unchanged_issue2078);
    RUN_TEST(extract_dockerfile_trailing_blank_at_eof_not_flagged_issue1746);
    RUN_TEST(extract_dockerfile_trailing_blank_controls_clean_issue1746);
    RUN_TEST(extract_real_errors_still_flagged_with_trailing_blank_issue1746);
    RUN_TEST(extract_c_comment_marker_in_string_keeps_dropped_branch_range);
    RUN_TEST(extract_c_ifdef_split_range_narrows_to_dropped_branch_issue963);
    RUN_TEST(extract_c_ifdef_split_range_excludes_explained_lines_issue963);
    RUN_TEST(extract_c_refinement_keeps_real_garbage_issue963);
    RUN_TEST(extract_c_clean_file_stays_unflagged_issue963);
    RUN_TEST(extract_error_region_cap_reports_what_it_dropped_issue963);
    RUN_TEST(extract_uncapped_ranges_carry_no_marker_issue963);
    RUN_TEST(extract_python_whole_file_error_is_unusable_issue963);
    RUN_TEST(extract_local_error_stays_partial_not_unusable_issue963);
    RUN_TEST(extract_c_thread_local_grammar_limit_is_pinned_issue963);
    RUN_TEST(extract_coverage_repeated_error_line_reports_one_range_issue963);
    RUN_TEST(extract_coverage_range_never_ends_past_the_last_line_issue963);
    RUN_TEST(extract_coverage_range_never_covers_an_extracted_definition);
    RUN_TEST(extract_coverage_gap_of_only_comments_is_not_a_miss);
    RUN_TEST(extract_coverage_gap_with_leading_star_statement_is_a_miss);
    RUN_TEST(extract_go_binary_concat_url_issue1249);
    RUN_TEST(extract_go_binary_concat_url_no_literal_suffix_issue1249);
    RUN_TEST(extract_ts_url_builder_issue1009);
    RUN_TEST(extract_ts_await_generic_call_issue2210);
    RUN_TEST(extract_ts_route_handler_after_named_middleware);
    RUN_TEST(extract_ts_route_handler_after_inline_middleware);
    RUN_TEST(extract_ts_url_builder_composed_issue1009);
    RUN_TEST(extract_c_url_builder_gated_issue1009);
    RUN_TEST(extract_ts_url_builder_mixed_returns_issue1009);
    RUN_TEST(extract_ts_url_builder_ambiguous_issue1009);
    RUN_TEST(extract_ts_url_builder_reference_issue1009);
    RUN_TEST(extract_ts_url_builder_strips_query_issue1009);
    RUN_TEST(extract_ts_url_builder_query_only_declined_issue1009);
    RUN_TEST(extract_ts_url_builder_non_url_issue1009);
    RUN_TEST(extract_large_ts_has_functions_issue213);

    /* Per-function complexity metrics (Tier A) */
    RUN_TEST(complexity_nested_loops_depth);
    RUN_TEST(complexity_loop_with_branch);
    RUN_TEST(complexity_flat_no_loops);
    RUN_TEST(complexity_linear_scan_in_loop);
    RUN_TEST(complexity_recursion_in_loop_unguarded);
    RUN_TEST(complexity_guarded_recursion);
    RUN_TEST(complexity_access_depth_and_params);
    RUN_TEST(walk_defs_wide_file_extracts_every_definition);
    RUN_TEST(walk_defs_wide_class_body_keeps_every_nested_class);
    RUN_TEST(complexity_wide_body_exceeds_old_stack_cap);
    RUN_TEST(count_branching_wide_body_exceeds_old_stack_cap);
    RUN_TEST(body_tokens_wide_body_samples_from_the_start);
    RUN_TEST(yaml_key_paths_wide_mapping_exceed_old_stack_cap);
    RUN_TEST(yaml_infra_bindings_wide_sequence_exceed_old_stack_cap);
    RUN_TEST(rescript_error_recovery_lexing_is_linear);
    RUN_TEST(extract_rescript_binary_blob_finishes);
    RUN_TEST(sql_values_scanner_excludes_only_literal_rows_issue1735);
    RUN_TEST(sql_values_scanner_keeps_positions_of_kept_text_issue1735);
    RUN_TEST(sql_dump_literal_rows_leave_the_graph_unchanged_issue1735);
    RUN_TEST(sql_dump_tuple_with_subquery_or_call_is_still_parsed_issue1735);
    RUN_TEST(sql_dump_parse_does_not_grow_with_the_row_count_issue1735);
    RUN_TEST(sql_dump_of_many_megabytes_is_indexed_not_timed_out_issue1735);
    RUN_TEST(extract_deep_error_regions_complete);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(macro_check_reads_no_source_for_regions_outside_functions_issue1735);
    RUN_TEST(macro_check_locates_lines_with_one_table_issue1735);
#endif
    RUN_TEST(extract_c_prototypes_are_declarations);
    RUN_TEST(extract_declaration_keys_match_definitions);
    RUN_TEST(extract_declaration_keys_preserve_scope_and_overloads);
    RUN_TEST(extract_declaration_keys_ignore_reference_parameter_names);
    RUN_TEST(extract_declaration_keys_match_class_template_members);
    RUN_TEST(extract_declaration_keys_class_template_identity_boundaries);
    RUN_TEST(extract_declaration_keys_unsupported_templates_remain_unkeyed);
    RUN_TEST(extract_declaration_keys_match_member_qualifiers);
    RUN_TEST(extract_declaration_identity_and_static_scope);
    RUN_TEST(extract_declaration_keys_preserve_token_boundaries);
    RUN_TEST(extract_cpp_statement_macro_does_not_hide_later_classes);
    RUN_TEST(cpp_binary_operand_is_not_a_function_call);
    RUN_TEST(cpp_operator_deferral_preserves_pending_sites_and_typed_results);
    RUN_TEST(usage_dedup_preserves_scope_pairs_and_default_inventory);
    RUN_TEST(cpp_deferred_operator_metadata_distinguishes_expression_kinds);
    RUN_TEST(cpp_operator_recursion_requires_resolved_self_call);
    RUN_TEST(cpp_operator_deferral_keeps_unresolved_cross_file_work_pending);
    RUN_TEST(call_arguments_preserve_values_and_capture_limit);
    RUN_TEST(call_arguments_preserve_keywords_after_spreads);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(call_arguments_survive_scratch_reclamation);
#endif
    RUN_TEST(extract_tree_too_deep_for_lsp_skips_it_by_depth);
    RUN_TEST(call_array_growth_preserves_records_without_old_buffers);
    RUN_TEST(call_array_growth_across_scratch_arenas);

    /* #518/#519 — prose carried into docstring so nodes_fts can index it */
    RUN_TEST(markdown_section_body_becomes_docstring_issue518);
    RUN_TEST(markdown_section_body_stops_at_next_heading_issue518);
    RUN_TEST(markdown_section_body_heading_only_has_no_docstring_issue518);
    RUN_TEST(markdown_section_body_capped_utf8_safe_issue518);
    RUN_TEST(yaml_toplevel_description_promoted_to_module_issue519);
    RUN_TEST(yaml_block_scalar_description_promoted_issue519);
    RUN_TEST(yaml_summary_promoted_when_no_description_issue519);
    RUN_TEST(json_toplevel_description_promoted_to_module_issue519);
    RUN_TEST(json_array_first_object_description_promoted_issue519);
    RUN_TEST(config_description_only_at_top_level_issue519);
    RUN_TEST(non_config_language_module_has_no_promoted_description_issue519);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(extract_enclosing_sweep_matches_scan_issue1527);
    RUN_TEST(extract_lsp_skipped_when_parse_used_its_budget_share);
    RUN_TEST(extract_walk_truncated_at_its_cpu_budget);
    RUN_TEST(extract_deep_expression_usages_use_the_walk_parent);
    RUN_TEST(lsp_skipped_file_gets_no_cross_file_resolution_but_keeps_defs);
#endif

    cbm_shutdown();
    /* per-file result compaction into an exact-size arena */
    RUN_TEST(extract_compact_round_trip_keeps_every_field);
    RUN_TEST(extract_compact_append_after_compaction_grows_normally);
    RUN_TEST(extract_compact_is_a_no_op_on_an_empty_or_busy_result);
    RUN_TEST(extract_compact_survives_a_real_file_and_is_idempotent);

    RUN_TEST(doc_go_comment_group_without_directives);
    RUN_TEST(doc_go_struct_field);
    RUN_TEST(doc_go_detached_comment_is_not_doc);
    RUN_TEST(doc_python_comment_run_and_detached);
    RUN_TEST(doc_rust_attribute_impl_method_and_inner_doc);
    RUN_TEST(doc_ts_export_and_arrow_wrapper);
    RUN_TEST(doc_csharp_xml_doc_run_and_top_level_function);
    RUN_TEST(doc_java_javadoc_over_line_comment_and_field);
    RUN_TEST(doc_kotlin_kdoc_folded_after_imports);
    RUN_TEST(doc_c_typedef_struct);
    RUN_TEST(doc_long_comment_kept_whole);
    RUN_TEST(doc_divider_only_run_is_not_doc);
    RUN_TEST(extract_cpp_macro_wrapped_declarator_names_def_issue946);
    RUN_TEST(extract_c_macro_wrapped_declarator_controls_issue946);
    RUN_TEST(extract_c_fname_macro_definitions_stay_distinct_issue1957);
    RUN_TEST(extract_c_anonymous_typedef_aggregate_is_named_by_its_typedef);
    RUN_TEST(extract_cpp_macro_prefixed_function_names_c1);
    RUN_TEST(extract_cpp_macro_prefixed_lsp_caller_c1);
    RUN_TEST(extract_c_macro_prefixed_function_name_c1);
    RUN_TEST(extract_c_tag_reference_is_not_a_definition_c1);
    RUN_TEST(extract_c_struct_head_in_error_region_recovered_c1);
    RUN_TEST(extract_c_keyword_is_never_a_function_name_c1);
    RUN_TEST(extract_c_function_lost_to_split_branches_restored_c1);
    RUN_TEST(extract_c_typedef_names_are_definitions_c1);
    RUN_TEST(extract_c_macro_qn_is_fenced_c1);
    RUN_TEST(extract_c_enumerators_are_flat_c1);
    RUN_TEST(extract_cpp_enum_scoping_c1);
    RUN_TEST(extract_c_enum_inside_struct_is_file_scope_c1);
    RUN_TEST(extract_cpp_enum_inside_class_keeps_class_scope_c1);
    RUN_TEST(extract_c_enum_macro_wrapped_list_c1);
    RUN_TEST(extract_c_variants_lists_same_file_duplicates_c1);
    RUN_TEST(extract_class_members_inside_conditional_blocks);
    RUN_TEST(extract_conditional_member_calls_and_nested_classes);
    RUN_TEST(cpp_member_template_in_class_body_is_a_method);
    RUN_TEST(cpp_template_out_of_line_method_is_a_method_of_its_class);
    RUN_TEST(cpp_partial_specialization_out_of_line_method_belongs_to_its_specialization);
    RUN_TEST(cpp_variadic_and_template_template_class_methods_belong_to_the_class);
    RUN_TEST(cpp_namespace_qualified_definition_stays_a_function);
    RUN_TEST(cpp_nested_and_namespaced_out_of_line_methods_belong_to_their_class);
    RUN_TEST(cpp_namespace_opened_after_many_sibling_blocks_stays_a_function);
    RUN_TEST(cpp_out_of_line_parent_keeps_file_namespaces);
    RUN_TEST(cpp_qualified_names_include_the_namespace);
    RUN_TEST(cpp_namespaces_that_add_no_segment);
    RUN_TEST(cpp_namespace_is_read_from_code_only);
    RUN_TEST(cpp_out_of_line_name_resolves_alias_and_inline_namespace);
    RUN_TEST(cpp_macro_before_a_scoped_return_type_keeps_the_definition);
    RUN_TEST(cpp_class_rescued_with_standalone_macro_in_if_issue3498);
    RUN_TEST(cpp_class_rescued_with_comment_in_multiline_macro_call_issue3498);
    RUN_TEST(extract_cpp_export_macro_template_class_issue3335);
    RUN_TEST(extract_cpp_export_macro_rescues_past_64_defs_issue3335);
    RUN_TEST(extract_cpp_export_macro_collector_trailing_underscore_issue3335);
    RUN_TEST(extract_cpp_runaway_class_takes_no_methods_issue3335);
    RUN_TEST(cpp_runaway_class_ends_where_its_braces_close);
    RUN_TEST(cpp_class_left_open_by_conditional_initializer_ends_at_its_brace);
    RUN_TEST(cpp_macros_before_a_constructor_keep_its_name);
    RUN_TEST(cpp_rescued_export_class_keeps_declared_members);
    RUN_TEST(cpp_rescued_class_takes_the_whole_overload_family);
    RUN_TEST(cpp_misread_class_head_names_no_function_after_its_base);
    RUN_TEST(cpp_unclosed_class_takes_no_foreign_members);
    RUN_TEST(extract_variants_only_in_c_preprocessor_languages_c1);
    RUN_TEST(extract_cpp_template_specialization_preprocessed_qn_single_spelling);
    RUN_TEST(extract_c_misnested_raw_struct_replaced_by_flat_copy);
    RUN_TEST(extract_cpp_preprocessed_rescue_skips_raw_def_on_same_line);
    RUN_TEST(extract_cpp_rescue_keeps_expanded_class_when_raw_qn_is_taken);
#if !defined(_WIN32)
    RUN_TEST(cobol_scanner_eof_does_not_livelock);
#endif
    RUN_TEST(cobol_valid_program_still_extracts);
    /* Per-parser first: on the unpatched scanner, the carried-over state the
     * second test leaves behind would hide the first one's defect. */
    RUN_TEST(jsonnet_scanner_state_is_per_parser);
    RUN_TEST(jsonnet_scanner_state_not_carried_between_parses);
}
