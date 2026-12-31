#pragma once
#include "cbm.h"
#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace cbm {
// Private, versioned records in native scalar representation. Only the
// definitions projection below is persisted; the others live for one run.
// Trees and active extraction trackers must be released before encoding.
// On failure, encode clears output and decode returns nullptr with an error.
// Array capacities normalize to their counts; allocation layout is not retained.
// max_bytes bounds encoded size and each decoded payload request.
// max_arena_capacity additionally bounds decoded arena block/buffer capacity.
// Neither limit includes the result struct, allocator overhead, or process RSS.
bool encode_result_snapshot(const CBMFileResult &result, std::vector<std::byte> &output,
                            size_t max_bytes, std::string &error);
CBMFileResult *decode_result_snapshot(std::span<const std::byte> input, size_t max_bytes,
                                      std::string &error, size_t max_arena_capacity = SIZE_MAX);
// The definitions projection (definitions, imports, field types, namespace):
// what cbm_pxc_collect_all_defs reads of a file. Stored in the index
// (file_defs.h), so a change of the encoding needs a new `magic`; a record of
// another encoding fails to decode and the update takes the full route.
bool encode_definitions_snapshot(const CBMFileResult &result, std::vector<std::byte> &output,
                                 size_t max_bytes, std::string &error);
CBMFileResult *decode_definitions_snapshot(std::span<const std::byte> input, size_t max_bytes,
                                           std::string &error);
// Owned projection for parallel registry and infrastructure passes only.
// Full resolution must use the stored complete result, never this projection.
CBMFileResult *make_registry_summary(const CBMFileResult &result, size_t max_bytes,
                                     std::string &error);
} // namespace cbm
