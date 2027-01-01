#pragma once

#include "duckdb/common/base_file_system.hpp"

namespace duckdb_vcs {

// Explicitly register a single local archive. The virtual namespace contains
// only immutable commit IDs (vcs://archive/<64 lowercase hex digits>.duckdb), never
// host paths, branches, or WAL files. The archive stays shared-locked for the
// lifetime of the registered filesystem.
duckdb::unique_ptr<duckdb::BaseFileSystem> MakeVersionedFileSystem(const std::string &archive_path);

} // namespace duckdb_vcs
