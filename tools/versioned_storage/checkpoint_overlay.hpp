#pragma once

#include "block_manifest.hpp"

#include <cstdio>
#include <memory>

namespace duckdb_vcs {

// Single-writer working image over an immutable checkpoint commit. Writes
// stage full dirty blocks in a private temporary spool, without modifying
// the archive. Only a caller-qualified, quiescent native
// checkpoint may be sealed/published. Not a WAL or transaction manager.
class CheckpointOverlay {
public:
	CheckpointOverlay(Store &store, const Hash &base_commit);
	CheckpointOverlay(const CheckpointOverlay &) = delete;
	CheckpointOverlay &operator=(const CheckpointOverlay &) = delete;

	uint64_t Size() const;
	std::string Read(uint64_t offset, size_t length) const;
	void Write(uint64_t offset, const std::string &bytes);
	void Truncate(uint64_t size);
	// Construct a complete, validated descriptor. Ref state is unchanged.
	Hash Seal();
	// Existing branches must still point to base_commit. A new branch may
	// be created from base_commit by passing a null expectation.
	Hash Publish(const std::string &branch, const std::optional<Hash> &expected,
	             uint64_t timestamp, const std::string &author, const std::string &message);

private:
	Store &store;
	BlockManifest manifest;
	const Hash base_commit;
	const CheckpointDescriptor base;
	std::string header;
	uint64_t size;
	// Original data bytes still visible after truncation (never grows).
	uint64_t base_visible;
	// One mutable scratch slot per dirty block. Neither the complete image
	// nor intermediate versions are retained in the archive or RAM.
	struct CloseSpool {
		void operator()(std::FILE *file) const noexcept { std::fclose(file); }
	};
	std::unique_ptr<std::FILE, CloseSpool> spool;
	std::map<BlockId, uint64_t> staged;
	std::vector<uint64_t> free_slots;
	uint64_t next_slot = 0;
	bool poisoned = false;

	void CheckHealthy() const;
	std::string ReadBlock(BlockId id) const;
	void StageBlock(BlockId id, const std::string &block);
};

} // namespace duckdb_vcs
