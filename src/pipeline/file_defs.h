/*
 * file_defs.h — each file's definitions, kept in the index (table file_defs).
 *
 * The cross-file LSP step resolves a file against the definitions of the whole
 * project. An incremental update reads only the changed files again; what the
 * others define comes from these records, so its calls are those of a full
 * index. A record is the zstd-compressed snapshot of the definitions projection
 * (result_snapshot.h), written for every file of a language with a cross-file
 * resolver.
 */
#pragma once
#include "cbm.h"
#include "discover/discover.h"
#include "store/store.h"
#include <string>
#include <vector>

namespace cbm {

struct FileDefs {
    std::string rel_path;
    std::vector<char> data; /* empty: the file was read and gave no result */
    int raw_len = 0;
};

/* The records of `files`, whose results are `cache` (an entry may be NULL).
 * A file whose record cannot be made is left out: the next update of the
 * project then finds it missing and takes the full route. */
std::vector<FileDefs> pack_file_defs(const cbm_file_info_t *files, int file_count,
                                     CBMFileResult *const *cache);

/* The result a record holds: definitions, imports and field types only. NULL
 * with *ok set for an empty record; NULL with *ok clear for a damaged one. */
CBMFileResult *unpack_file_defs(const FileDefs &record, bool *ok);

/* Read or replace the project's records. */
bool load_file_defs(cbm_store_t *store, const char *project, std::vector<FileDefs> &out);
bool save_file_defs(cbm_store_t *store, const char *project, const std::vector<FileDefs> &records);

} // namespace cbm
