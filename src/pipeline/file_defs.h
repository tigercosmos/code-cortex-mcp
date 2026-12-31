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
#include <unordered_map>
#include <unordered_set>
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

/* ── What a change of definitions reaches ────────────────────────────
 *
 * A file's edges come from its own text and from the definitions its names can
 * stand for. When an update adds, removes or alters a definition, an unchanged
 * file can therefore resolve differently only if it spells a name of that
 * definition. DefinitionChanges collects those names, and find_mentions finds
 * the files by reading them: the text on disk is the one the index was built
 * from, and no index of names has to be stored or kept up to date. */
struct DefinitionChanges {
    std::unordered_set<std::string> names; /* a file that spells one resolves again */
    /* What a changed file imports is visible through that file only: a name in
     * `imported` counts in a file that also spells one of `modules`. */
    std::unordered_set<std::string> imported;
    std::unordered_set<std::string> modules;
    /* A type and the bases it gained or lost, by name. The members it inherits
     * are used without naming the type. */
    std::unordered_map<std::string, std::unordered_set<std::string>> bases;
    /* Types with a member that is used without being named (a constructor, a
     * Python `__eq__`): the types derived from them are concerned too. */
    std::unordered_set<std::string> implicit;
    /* C and C++ files that include something else now, or whose operators
     * changed: every file that includes them is concerned. */
    std::unordered_set<std::string> headers;
    std::unordered_set<std::string> new_headers; /* names of such files that are new */

    bool empty() const {
        return names.empty() && imported.empty() && bases.empty() && implicit.empty() &&
               headers.empty();
    }
    /* Record a definition named `name`, a member of `owner` (may be empty). */
    void add(const char *rel_path, const char *name, const std::string &owner);
};

/* The identifier of `name` a text that uses it must spell: past any scope and
 * without template arguments. Empty for a name without one (`$`). */
std::string spelled_name(const char *name);

/* QNs of the functions a Python function defines for itself. No other file can
 * name one, and the name index leaves them out (cbm_registry_add_lang_in_module).
 * A local class is not among them: its objects can leave the function. */
std::unordered_set<std::string> local_functions(CBMLanguage language, const CBMFileResult *result);

/* Compare what a file's record held with what the file gives now; either may be
 * NULL (no definitions). `moved`: the file is new or deleted. */
void compare_definitions(const cbm_file_info_t &file, const CBMFileResult *before,
                         const CBMFileResult *after, bool moved, DefinitionChanges &out);

/* A C++ overload is named by its place in the file (`f@overload_812`), so an
 * edit above it gives the same function another qualified name. Overloads of a
 * family as large as before are taken for the same ones, in their order. */
class OverloadNames {
  public:
    void pair(std::vector<std::string> before, std::vector<std::string> after);
    std::string to_new(const std::string &qn) const {
        return look_up(to_new_, qn);
    }
    std::string to_old(const std::string &qn) const {
        return look_up(to_old_, qn);
    }
    bool empty() const {
        return to_new_.empty();
    }

  private:
    static std::string look_up(const std::unordered_map<std::string, std::string> &names,
                               const std::string &qn);
    std::unordered_map<std::string, std::string> to_new_;
    std::unordered_map<std::string, std::string> to_old_;
};

enum : unsigned char {
    MENTIONS_NAME = 1,   /* one of names */
    MENTIONS_IMPORT = 2, /* one of imported */
    MENTIONS_MODULE = 4, /* one of modules */
    MENTIONS_HEADER = 8, /* one of new_headers */
};

/* Read every file that `skip` does not mark. (*found)[i] receives the MENTIONS_
 * bits of files[i]; *types the names of `bases` that some file spells. */
void find_mentions(const cbm_file_info_t *files, int file_count, const bool *skip,
                   const DefinitionChanges &changes, std::vector<unsigned char> *found,
                   std::unordered_set<std::string> *types);

} // namespace cbm
