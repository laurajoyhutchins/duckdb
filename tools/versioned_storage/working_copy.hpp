#pragma once

#include "store.hpp"
#include "versioned_file_system.hpp"

#include <functional>

namespace duckdb {
class ClientContext;
class Connection;
} // namespace duckdb

namespace duckdb_vcs {

// Internal native integration contract. These are declarations only until M2c
// is implemented; never substitute simulated storage for DuckDB's native WAL.
enum class WorkingCopyPhase {
	WAL_START,
	BLOCKS_SYNCED,
	HEADER_SYNCED,
	WORKING_GENERATION_SYNCED,
	WAL_FINISHED,
	COMMIT_SYNCED,
	REF_SYNCED,
	WAL_ROTATED_UNLOCKED,
	SECONDARY_WAL_RENAMED
};
using WorkingCopyFaultHook = std::function<void(WorkingCopyPhase)>;

// One exclusive writer for a repository. The working URI and its companion WAL
// paths are resolved entirely inside the mounted generation. The filesystem
// owns its archive lock and working-state lifetime. No host-path fallback.
// A nonempty fault hook is only accepted by an explicitly test-enabled build.
duckdb::unique_ptr<duckdb::BaseFileSystem>
MakeWritableVersionedFileSystem(const std::string &archive, const std::string &branch,
                               WorkingCopyFaultHook hook = {});

// Publish a complete, validated, durable native checkpoint and compare-and-swap
// the branch. Reject active SQL transactions and stale expectations. An error
// must not silently discard previously acknowledged SQL transactions. Recover
// an interrupted publication before allowing another writer.
//
// ClientContext is the engine-facing entry point (SQL functions bind to the
// caller's context, not a newly created connection). The Connection overload
// is the native test/embedding adapter and must delegate to the same context.
Hash PublishWorkingCopy(duckdb::ClientContext &context, const std::string &catalog,
                        const Hash &expected, uint64_t timestamp, const std::string &author,
                        const std::string &message);
Hash PublishWorkingCopy(duckdb::Connection &connection, const std::string &catalog,
                        const Hash &expected, uint64_t timestamp, const std::string &author,
                        const std::string &message);

} // namespace duckdb_vcs
