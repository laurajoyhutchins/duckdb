#pragma once

#include "store.hpp"

namespace duckdb_vcs {

using BlockId = uint64_t;

struct BlockChange {
	BlockId id;
	std::optional<Hash> before;
	std::optional<Hash> after;
};

struct BlockDiff {
	std::vector<BlockChange> changes;
	// Number of non-identical node pairs inspected (including one-sided nodes).
	size_t visited = 0;
};

// A persistent, sparse, radix-16 Merkle map of block IDs to data chunks.
// All public operations accept immutable roots. Updates return new roots.
class BlockManifest {
public:
	explicit BlockManifest(Store &store);
	Hash Empty();
	std::optional<Hash> Lookup(const Hash &root, BlockId id) const;
	std::optional<std::string> Read(const Hash &root, BlockId id) const;
	Hash Write(const Hash &root, BlockId id, const std::string &bytes);
	Hash Set(const Hash &root, BlockId id, const Hash &chunk);
	Hash Erase(const Hash &root, BlockId id);
	BlockDiff Diff(const Hash &before, const Hash &after) const;

private:
	Store &store;
	void CheckRoot(const Hash &root) const;
	std::optional<Hash> Rewrite(const std::optional<Hash> &prior, uint8_t depth, BlockId id,
	                            const std::optional<Hash> &replacement);
	void DiffNodes(const std::optional<Hash> &before, const std::optional<Hash> &after, uint8_t depth,
	               BlockId prefix, BlockDiff &result) const;
};

} // namespace duckdb_vcs
