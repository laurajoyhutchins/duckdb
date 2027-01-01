#pragma once

#include "block_manifest.hpp"

namespace duckdb_vcs {

// Lossless adapter for quiescent native DuckDB checkpoint images. This is
// not an in-engine DuckDB BlockManager and does not accept active WALs.
class CheckpointArchive {
public:
	explicit CheckpointArchive(Store &store);
	Hash Capture(const std::string &path, const std::optional<Hash> &prior = std::nullopt);
	std::string Read(const Hash &checkpoint, uint64_t offset, size_t length) const;
	void Restore(const Hash &checkpoint, const std::string &path) const;

private:
	Store &store;
	BlockManifest manifest;
};

} // namespace duckdb_vcs
