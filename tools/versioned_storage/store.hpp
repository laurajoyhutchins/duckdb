#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace duckdb_vcs {

// Experimental M0/M1/M2; not a DuckDB file format or public DuckDB API.
using Hash = std::string; // lowercase hex SHA-256 of a typed object

// Radix-16 trie node: depth 0 is a root, depth 15 points to data chunks.
struct ManifestNode {
	uint8_t depth = 0;
	std::array<std::optional<Hash>, 16> children;
};

// Native DuckDB checkpoint image descriptor (unencrypted little-endian format).
constexpr uint64_t CHECKPOINT_HEADER_SIZE = 3 * 4096;
struct CheckpointDescriptor {
	Hash header;
	Hash manifest;
	uint64_t file_size = 0;
	uint64_t block_size = 0;
	uint64_t native_block_count = 0;
	uint64_t iteration = 0;
	uint64_t metadata_root = 0;
	uint64_t free_list = 0;
	uint64_t active_header = 0;
	uint64_t main_version = 0;
	uint64_t storage_version = 0;
};

// Parse and check all three native header checksums and file geometry.
CheckpointDescriptor InspectCheckpointHeader(const std::string &header, uint64_t file_size);

struct Commit {
	std::string root;
	std::vector<Hash> parents;
	uint64_t timestamp;
	std::string author;
	std::string message;
};

enum class StoreAccess { READ_WRITE, READ_ONLY };

class Store {
public:
	explicit Store(const std::string &path, StoreAccess access = StoreAccess::READ_WRITE);
	~Store();
	StoreAccess Access() const { return access; }
	Store(const Store &) = delete;
	Store &operator=(const Store &) = delete;

	Hash PutChunk(const std::string &bytes);
	std::string GetChunk(const Hash &id) const;
	Hash PutManifestNode(const ManifestNode &node);
	ManifestNode GetManifestNode(const Hash &id) const;
	Hash PutCheckpoint(const CheckpointDescriptor &checkpoint);
	CheckpointDescriptor GetCheckpoint(const Hash &id) const;
	Hash PutCommit(const Commit &commit);
	Commit GetCommit(const Hash &id) const;
	std::optional<Hash> Head(const std::string &branch) const;
	// Compare-and-swap. nullopt means the branch must not exist.
	// A ref update is durable before returning. A stale expectation throws.
	void Advance(const std::string &branch, const std::optional<Hash> &expected, const Hash &next);
	size_t ChunkCount() const;
	size_t CommitCount() const;
	size_t ManifestNodeCount() const;

private:
	const StoreAccess access;
	int fd = -1;
	bool poisoned = false;
	// Payloads remain on disk; only locations and manifest/commit metadata are indexed.
	struct ChunkLocation {
		uint64_t offset;
		size_t length;
	};
	std::map<Hash, ChunkLocation> chunks;
	std::map<Hash, Commit> commits;
	std::map<Hash, ManifestNode> nodes;
	std::map<Hash, CheckpointDescriptor> checkpoints;
	std::map<std::string, Hash> refs;

	void Recover();
	void Append(const std::string &record);
	void Apply(const std::string &record, uint64_t payload_offset);
	void CheckManifestNode(const ManifestNode &node) const;
	void CheckCheckpoint(const CheckpointDescriptor &checkpoint) const;
	void CheckCheckpointBlocks(const Hash &node, uint64_t prefix, uint64_t &next,
	                           uint64_t count, uint64_t block_size) const;
	void CheckCommit(const Commit &commit) const;
	void CheckRef(const std::string &branch, const std::optional<Hash> &expected, const Hash &next) const;
	void CheckHealthy() const;
	void CheckWritable() const;
};

} // namespace duckdb_vcs
