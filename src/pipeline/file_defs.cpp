#include "pipeline/file_defs.h"
#include "foundation/log.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/result_snapshot.h"
#include "pipeline/worker_pool.h"
#include "zstd_store.h"
#include <climits>
#include <cstddef>
#include <span>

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
    if (!cbm_pxc_has_cross_lsp(job->files[i].language) || !job->files[i].rel_path) {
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
} // namespace cbm
