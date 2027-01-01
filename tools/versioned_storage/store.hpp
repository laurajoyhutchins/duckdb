#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace duckdb_vcs {

// Experimental M0; not a DuckDB file format or public DuckDB API.
using Hash = std::string; // lowercase hex SHA-256 of a typed object

struct Commit {
	std::string root;
	std::vector<Hash> parents;
	uint64_t timestamp;
	std::string author;
	std::string message;
};

class Store {
public:
	explicit Store(const std::string &path);
	~Store();
	Store(const Store &) = delete;
	Store &operator=(const Store &) = delete;

	Hash PutChunk(const std::string &bytes);
	std::string GetChunk(const Hash &id) const;
	Hash PutCommit(const Commit &commit);
	Commit GetCommit(const Hash &id) const;
	std::optional<Hash> Head(const std::string &branch) const;
	// Compare-and-swap. nullopt means the branch must not exist.
	// A ref update is durable before returning. A stale expectation throws.
	void Advance(const std::string &branch, const std::optional<Hash> &expected, const Hash &next);
	size_t ChunkCount() const;
	size_t CommitCount() const;

private:
	int fd = -1;
	bool poisoned = false;
	std::map<Hash, std::string> chunks;
	std::map<Hash, Commit> commits;
	std::map<std::string, Hash> refs;

	void Recover();
	void Append(const std::string &record);
	void Apply(const std::string &record);
	void CheckCommit(const Commit &commit) const;
	void CheckRef(const std::string &branch, const std::optional<Hash> &expected, const Hash &next) const;
	void CheckHealthy() const;
};

} // namespace duckdb_vcs
