#include "pipeline/file_defs.h"
#include "foundation/cbm_atomic.h"
#include "foundation/compat_fs.h"
#include "foundation/log.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/result_snapshot.h"
#include "pipeline/worker_pool.h"
#include "zstd_store.h"
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string_view>

namespace cbm {
namespace {
enum { FILE_DEFS_ZSTD_LEVEL = 3 };
constexpr size_t MAX_RAW_BYTES = 256ULL * 1024 * 1024;

struct PackJob {
    const cbm_file_info_t *files;
    CBMFileResult *const *cache;
    std::vector<FileDefs> *out;
    std::vector<char> *made; /* bytes, not vector<bool>: workers write side by side */
};

void pack_one(int i, void *userdata) {
    auto *job = static_cast<PackJob *>(userdata);
    /* Files of other languages (Clojure) are resolved by their namespace. */
    if (!job->files[i].rel_path || (!cbm_pxc_has_cross_lsp(job->files[i].language) &&
                                    !(job->cache[i] && job->cache[i]->namespace_name))) {
        return;
    }
    FileDefs &record = (*job->out)[(size_t)i];
    record.rel_path = job->files[i].rel_path;
    if (!job->cache[i]) {
        (*job->made)[(size_t)i] = 1;
        return;
    }
    std::vector<std::byte> raw;
    std::string error;
    if (!encode_definitions_snapshot(*job->cache[i], raw, MAX_RAW_BYTES, error)) {
        cbm_log_warn("file_defs.encode_failed", "path", record.rel_path.c_str(), "reason",
                     error.c_str());
        return;
    }
    record.data.resize(cbm_zstd_compress_bound(raw.size()));
    int64_t n = cbm_zstd_compress(reinterpret_cast<const char *>(raw.data()), raw.size(),
                                  record.data.data(), record.data.size(), FILE_DEFS_ZSTD_LEVEL);
    if (n <= 0) {
        cbm_log_warn("file_defs.compress_failed", "path", record.rel_path.c_str());
        return;
    }
    record.data.resize((size_t)n);
    record.data.shrink_to_fit();
    record.raw_len = (int)raw.size();
    (*job->made)[(size_t)i] = 1;
}
} // namespace

std::vector<FileDefs> pack_file_defs(const cbm_file_info_t *files, int file_count,
                                     CBMFileResult *const *cache) {
    std::vector<FileDefs> all((size_t)file_count);
    std::vector<char> made((size_t)file_count, 0);
    PackJob job = {files, cache, &all, &made};
    cbm_parallel_for(file_count, pack_one, &job, {});
    std::vector<FileDefs> out;
    for (size_t i = 0; i < all.size(); i++) {
        if (made[i]) {
            out.push_back(std::move(all[i]));
        }
    }
    return out;
}

CBMFileResult *unpack_file_defs(const FileDefs &record, bool *ok) {
    *ok = record.data.empty() && record.raw_len == 0;
    if (record.data.empty() || record.raw_len <= 0 || (size_t)record.raw_len > MAX_RAW_BYTES) {
        return nullptr;
    }
    std::vector<std::byte> raw((size_t)record.raw_len);
    if (cbm_zstd_decompress(record.data.data(), record.data.size(),
                            reinterpret_cast<char *>(raw.data()), raw.size()) != record.raw_len) {
        return nullptr;
    }
    std::string error;
    CBMFileResult *result = decode_definitions_snapshot(raw, MAX_RAW_BYTES, error);
    *ok = result != nullptr;
    return result;
}

bool load_file_defs(cbm_store_t *store, const char *project, std::vector<FileDefs> &out) {
    out.clear();
    return cbm_store_file_defs_each(
               store, project,
               [](const char *rel_path, const void *data, int len, int raw_len, void *userdata) {
                   const char *bytes = static_cast<const char *>(data);
                   static_cast<std::vector<FileDefs> *>(userdata)->push_back(
                       {rel_path, std::vector<char>(bytes, bytes + len), raw_len});
               },
               &out) == CBM_STORE_OK;
}

bool save_file_defs(cbm_store_t *store, const char *project, const std::vector<FileDefs> &records) {
    std::vector<cbm_file_defs_row_t> rows;
    rows.reserve(records.size());
    for (const FileDefs &r : records) {
        if (r.data.size() <= INT_MAX) {
            rows.push_back({r.rel_path.c_str(), r.data.data(), (int)r.data.size(), r.raw_len});
        }
    }
    return cbm_store_file_defs_replace(store, project, rows.data(), (int)rows.size()) ==
           CBM_STORE_OK;
}

/* ── What a change of definitions reaches ────────────────────────── */

namespace {
constexpr std::string_view OVERLOAD_MARK = "@overload_";

bool is_name_byte(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c >= 0x80;
}

/* `text` past its last scope separator. */
std::string_view unscoped(std::string_view text) {
    size_t cut = text.find('<');
    if (cut != std::string_view::npos && cut > 0) {
        text = text.substr(0, cut);
    }
    size_t at = text.find_last_of(".:/\\");
    return at == std::string_view::npos || at + 1 == text.size() ? text : text.substr(at + 1);
}

bool is_index_file(std::string_view stem) {
    return stem == "__init__" || stem == "index" || stem == "mod" || stem == "lib";
}

/* What an import statement elsewhere calls the file: its stem, or the name of
 * the directory it stands for. */
std::string module_name(const char *rel_path) {
    std::string_view path = rel_path;
    size_t slash = path.rfind('/');
    std::string_view leaf = slash == std::string_view::npos ? path : path.substr(slash + 1);
    std::string_view stem = leaf.substr(0, leaf.find('.', 1));
    if (is_index_file(stem) && slash != std::string_view::npos) {
        std::string_view dir = path.substr(0, slash);
        size_t up = dir.rfind('/');
        stem = up == std::string_view::npos ? dir : dir.substr(up + 1);
    }
    return spelled_name(std::string(stem).c_str());
}

void append(std::string &out, const char *text) {
    out += text ? text : "";
    out += '\x1f';
}

void append(std::string &out, const char *const *list) {
    for (; list && *list; list++) {
        out += *list;
        out += '\x1e';
    }
    out += '\x1f';
}

/* Two C++ names hold a place in the file, which every edit above it moves: a
 * declaration's (`__decl_<path>_<line>_<column>.`) and an overload's
 * (`<family>@overload_<offset>`, cbm_overload_qn). */
std::string without_position(const char *qn) {
    std::string out = qn ? qn : "";
    size_t mark = out.find("__decl_");
    size_t end = mark == std::string::npos ? mark : out.find('.', mark);
    if (end != std::string::npos) {
        out.erase(mark, end - mark);
    }
    for (size_t at = 0; (at = out.find(OVERLOAD_MARK, at)) != std::string::npos;) {
        at += OVERLOAD_MARK.size();
        size_t digits = out.find_first_not_of("0123456789", at);
        out.erase(at, digits == std::string::npos ? digits : digits - at);
    }
    return out;
}

/* A stand-in every file that uses a Python builtin defines for itself. */
bool is_builtin(const char *qn) {
    return qn && std::string_view(qn).starts_with("builtins.");
}

struct DefEntry {
    const CBMDefinition *def;
    int balance; /* times seen after the change less times seen before */
};
typedef std::unordered_map<std::string, DefEntry> DefTexts;

/* Everything the cross-file step reads of a definition (project_definitions in
 * result_snapshot.cpp), as one text. */
void count_defs(DefTexts &texts, CBMLanguage language, const CBMFileResult *result, int step) {
    const std::unordered_set<std::string> locals = local_functions(language, result);
    std::unordered_map<std::string, int> overloads; /* seen of each family: their order counts */
    for (int i = 0; result && i < result->defs.count; i++) {
        const CBMDefinition &d = result->defs.items[i];
        if (!d.name || is_builtin(d.qualified_name) ||
            (!locals.empty() && d.qualified_name && locals.count(d.qualified_name))) {
            continue;
        }
        std::string text = without_position(d.qualified_name);
        if (text.find(OVERLOAD_MARK) != std::string::npos) {
            text += std::to_string(overloads[text]++);
        }
        text += '\x1f';
        for (const char *part : {d.name, d.label, d.parent_class, d.return_type, d.declaration_key,
                                 d.alias_target, d.value_type, d.go_embedded, d.go_type_params}) {
            append(text, part);
        }
        append(text, d.param_types);
        append(text, d.base_classes);
        auto entry = texts.try_emplace(std::move(text), DefEntry{&d, 0}).first;
        entry->second.balance += step;
    }
}

/* The names of a type's bases, embedded types included. */
std::unordered_set<std::string> base_names(const CBMDefinition &d) {
    std::unordered_set<std::string> out;
    for (const char *const *base = d.base_classes; base && *base; base++) {
        out.insert(spelled_name(*base));
    }
    std::string_view rest = d.go_embedded ? d.go_embedded : "";
    while (!rest.empty()) {
        size_t bar = rest.find('|');
        out.insert(spelled_name(std::string(rest.substr(0, bar)).c_str()));
        rest = bar == std::string_view::npos ? "" : rest.substr(bar + 1);
    }
    out.erase("");
    return out;
}

std::unordered_set<std::string> import_texts(const CBMFileResult *result) {
    std::unordered_set<std::string> out;
    for (int i = 0; result && i < result->imports.count; i++) {
        const CBMImport &imp = result->imports.items[i];
        std::string text;
        append(text, imp.local_name);
        append(text, imp.module_path);
        out.insert(std::move(text));
    }
    return out;
}
} // namespace

void OverloadNames::pair(std::vector<std::string> before, std::vector<std::string> after) {
    auto group = [](const std::vector<std::string> &qns) {
        std::map<std::string, std::map<unsigned long, std::string>> families;
        for (const std::string &qn : qns) {
            size_t at = qn.rfind(OVERLOAD_MARK);
            if (at != std::string::npos) {
                const char *offset = qn.c_str() + at + OVERLOAD_MARK.size();
                families[qn.substr(0, at)][strtoul(offset, NULL, 10)] = qn;
            }
        }
        return families;
    };
    auto old_families = group(before);
    for (const auto &[family, now] : group(after)) {
        const auto &old = old_families[family];
        if (old.size() != now.size()) {
            continue;
        }
        for (auto o = old.begin(), n = now.begin(); o != old.end(); ++o, ++n) {
            if (o->second != n->second) {
                to_new_[o->second] = n->second;
                to_old_[n->second] = o->second;
            }
        }
    }
}

std::string OverloadNames::look_up(const std::unordered_map<std::string, std::string> &names,
                                   const std::string &qn) {
    size_t at = names.empty() ? std::string::npos : qn.find(OVERLOAD_MARK);
    if (at == std::string::npos) {
        return qn;
    }
    size_t end = qn.find_first_not_of("0123456789", at + OVERLOAD_MARK.size());
    auto it = names.find(qn.substr(0, end));
    return it == names.end() ? qn : it->second + (end == std::string::npos ? "" : qn.substr(end));
}

std::string spelled_name(const char *name) {
    std::string_view text = unscoped(name ? name : "");
    std::string_view best;
    for (size_t i = 0; i < text.size();) {
        size_t start = i;
        while (i < text.size() && is_name_byte((unsigned char)text[i])) {
            i++;
        }
        if (i - start > best.size()) {
            best = text.substr(start, i - start);
        }
        i += i == start;
    }
    return std::string(best);
}

void DefinitionChanges::add(const char *rel_path, const char *name, const std::string &owner) {
    std::string spelled = spelled_name(name);
    size_t n = spelled.size();
    bool dunder = n > 4 && spelled.starts_with("__") && spelled.ends_with("__");
    if (spelled == "operator") {
        headers.insert(rel_path); /* `a == b` names nothing */
    }
    if (!owner.empty() &&
        (dunder || spelled == "constructor" || spelled == "initialize" || spelled == "init" ||
         spelled == "__construct" || spelled == "__invoke" || spelled == "__call")) {
        implicit.insert(owner);
        if (dunder || spelled == "constructor") {
            return; /* nearly every file has one of its own */
        }
    }
    if (!spelled.empty()) {
        names.insert(std::move(spelled));
    }
}

std::unordered_set<std::string> local_functions(CBMLanguage language, const CBMFileResult *result) {
    std::unordered_set<std::string_view> callables;
    std::unordered_set<std::string> out;
    for (int pass = 0; language == CBM_LANG_PYTHON && result && pass < 2; pass++) {
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition &d = result->defs.items[i];
            if (!d.qualified_name || !d.label) {
                continue;
            }
            std::string_view qn = d.qualified_name;
            bool function = strcmp(d.label, "Function") == 0;
            if (pass == 0 && (function || strcmp(d.label, "Method") == 0)) {
                callables.insert(qn);
            } else if (pass == 1 && function && callables.count(qn.substr(0, qn.rfind('.')))) {
                out.insert(std::string(qn));
            }
        }
    }
    return out;
}

void compare_definitions(const cbm_file_info_t &file, const CBMFileResult *before,
                         const CBMFileResult *after, bool moved, DefinitionChanges &out) {
    DefTexts texts;
    count_defs(texts, file.language, before, -1);
    count_defs(texts, file.language, after, 1);
    auto scope_of = [](const CBMFileResult *result) {
        return result && result->namespace_name ? result->namespace_name : "";
    };
    const char *scope[2] = {scope_of(before), scope_of(after)};
    bool renamed_scope = strcmp(scope[0], scope[1]) != 0;
    /* A type's bases, once on each side: what is left is gained or lost. */
    std::unordered_map<std::string, std::unordered_map<std::string, int>> bases;
    for (const auto &[text, entry] : texts) {
        if (entry.balance == 0 && !renamed_scope) {
            continue;
        }
        const CBMDefinition &d = *entry.def;
        out.add(file.rel_path, d.name, spelled_name(d.parent_class));
        std::unordered_set<std::string> own = base_names(d);
        if (!own.empty()) {
            auto &counts = bases[spelled_name(d.name)];
            for (const std::string &base : own) {
                counts[base] += renamed_scope ? 1 : entry.balance;
            }
        }
    }
    for (const auto &[type, counts] : bases) {
        for (const auto &[base, balance] : counts) {
            if (balance != 0) {
                out.bases[type].insert(base);
            }
        }
    }
    if (renamed_scope) {
        out.names.insert(spelled_name(scope[0]));
        out.names.insert(spelled_name(scope[1]));
    }

    std::unordered_set<std::string> fields[2];
    for (int side = 0; side < 2; side++) {
        const CBMFileResult *r = side ? after : before;
        for (int i = 0; r && i < r->field_types.count; i++) {
            const CBMFieldType &f = r->field_types.items[i];
            std::string text;
            for (const char *part : {f.field_name, f.class_qn, f.type_text}) {
                append(text, part);
            }
            fields[side].insert(std::move(text));
        }
    }
    const std::unordered_set<std::string> imports[2] = {import_texts(before), import_texts(after)};
    bool c_family = cbm_pxc_same_family(file.language, CBM_LANG_CPP);
    for (int side = 0; side < 2; side++) {
        for (const std::string &text : fields[side]) {
            if (!fields[1 - side].count(text)) {
                out.names.insert(spelled_name(text.substr(0, text.find('\x1f')).c_str()));
            }
        }
        for (const std::string &text : imports[side]) {
            if (imports[1 - side].count(text)) {
                continue;
            }
            if (c_family) {
                out.headers.insert(file.rel_path);
                break;
            }
            size_t cut = text.find('\x1f');
            out.imported.insert(spelled_name(text.substr(0, cut).c_str()));
            out.imported.insert(spelled_name(text.substr(cut + 1, text.size() - cut - 2).c_str()));
            out.modules.insert(module_name(file.rel_path));
        }
    }
    if (moved) {
        std::string module = module_name(file.rel_path);
        if (file.language != CBM_LANG_GO) { /* a Go file is never named */
            out.names.insert(module);
        }
        if (!before && out.headers.count(file.rel_path)) {
            out.new_headers.insert(module);
        }
    }
    out.names.erase("");
    out.imported.erase("");
    out.modules.erase("");
    out.new_headers.erase("");
}

namespace {
struct ScanJob {
    const cbm_file_info_t *files;
    const bool *skip;
    std::unordered_map<std::string_view, int> index; /* name -> entry */
    std::vector<unsigned char> bits;                 /* per entry */
    std::unique_ptr<std::atomic<bool>[]> seen;       /* per entry, when watched */
    std::vector<char> watched;
    std::vector<unsigned char> *found;
    unsigned char all = 0; /* every bit an entry can give */
    bool watching = false;

    int entry(const std::string &name) {
        auto [it, added] = index.emplace(name, (int)bits.size());
        if (added) {
            bits.push_back(0);
            watched.push_back(0);
        }
        return it->second;
    }
    void add(const std::unordered_set<std::string> &names, unsigned char bit) {
        for (const std::string &name : names) {
            bits[(size_t)entry(name)] |= bit;
            all |= bit;
        }
    }
};

void scan_one(int i, void *userdata) {
    auto *job = static_cast<ScanJob *>(userdata);
    if (job->skip[i]) {
        return;
    }
    FILE *f = cbm_fopen(job->files[i].path, "rb");
    if (!f) {
        return;
    }
    std::vector<char> text((size_t)(job->files[i].size > 0 ? job->files[i].size : 0) + 1);
    size_t size = 0;
    for (size_t n; (n = fread(text.data() + size, 1, text.size() - size, f)) > 0;) {
        size += n;
        if (size == text.size()) {
            text.resize(text.size() * 2);
        }
    }
    (void)fclose(f);
    unsigned char bits = 0;
    for (size_t at = 0; at < size;) {
        size_t start = at;
        while (at < size && is_name_byte((unsigned char)text[at])) {
            at++;
        }
        if (at == start) {
            at++;
            continue;
        }
        auto it = job->index.find(std::string_view(text.data() + start, at - start));
        if (it == job->index.end()) {
            continue;
        }
        size_t entry = (size_t)it->second;
        bits |= job->bits[entry];
        if (job->watched[entry]) {
            job->seen[entry].store(true, std::memory_order_relaxed);
        }
        if (bits == job->all && !job->watching) {
            break;
        }
    }
    (*job->found)[(size_t)i] = bits;
}
} // namespace

void find_mentions(const cbm_file_info_t *files, int file_count, const bool *skip,
                   const DefinitionChanges &changes, std::vector<unsigned char> *found,
                   std::unordered_set<std::string> *types) {
    found->assign((size_t)file_count, 0);
    types->clear();
    ScanJob job;
    job.files = files;
    job.skip = skip;
    job.found = found;
    job.add(changes.names, MENTIONS_NAME);
    job.add(changes.imported, MENTIONS_IMPORT);
    job.add(changes.modules, MENTIONS_MODULE);
    job.add(changes.new_headers, MENTIONS_HEADER);
    for (const auto &item : changes.bases) {
        job.watched[(size_t)job.entry(item.first)] = 1;
        job.watching = true;
    }
    if (job.index.empty()) {
        return;
    }
    job.seen.reset(new std::atomic<bool>[job.bits.size()]());
    cbm_parallel_for(file_count, scan_one, &job, {});
    for (const auto &item : changes.bases) {
        if (job.seen[(size_t)job.entry(item.first)].load()) {
            types->insert(item.first);
        }
    }
}
} // namespace cbm
