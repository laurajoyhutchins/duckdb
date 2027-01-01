#include "checkpoint_overlay.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <limits>
#include <stdexcept>

namespace duckdb_vcs {
namespace {
constexpr uint64_t MAX_FILE_SIZE = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());

void CheckSize(uint64_t size) {
	if (size < CHECKPOINT_HEADER_SIZE) {
		throw std::runtime_error("cannot truncate below native checkpoint headers");
	}
	if (size > MAX_FILE_SIZE) {
		throw std::runtime_error("checkpoint size outside supported file range");
	}
}

[[noreturn]] void SpoolError(const char *operation) {
	const auto code = errno;
	throw std::runtime_error(std::string(operation) + ": " + std::strerror(code));
}

void ScratchIO(int fd, char *buffer, size_t count, uint64_t offset, bool write) {
	size_t done = 0;
	while (done < count) {
		const auto n = write ? pwrite(fd, buffer + done, count - done, static_cast<off_t>(offset + done))
		                     : pread(fd, buffer + done, count - done, static_cast<off_t>(offset + done));
		if (n < 0 && errno == EINTR) continue;
		if (n < 0) SpoolError(write ? "write overlay spool" : "read overlay spool");
		if (n == 0) throw std::runtime_error("short overlay spool IO");
		done += static_cast<size_t>(n);
	}
}

uint64_t BlocksFor(uint64_t data_bytes, uint64_t block_size) {
	return data_bytes / block_size + (data_bytes % block_size != 0);
}
} // namespace

CheckpointOverlay::CheckpointOverlay(Store &store, const Hash &base_commit)
    : store(store), manifest(store), base_commit(base_commit), base(store.GetCheckpoint(store.GetCommit(base_commit).root)),
      header(store.GetChunk(base.header)), size(base.file_size), base_visible(base.file_size - CHECKPOINT_HEADER_SIZE) {
	CheckSize(size);
	if (store.Access() == StoreAccess::READ_ONLY) {
		throw std::runtime_error("cannot create overlay on a read-only store");
	}
	spool.reset(std::tmpfile());
	if (!spool) SpoolError("create private overlay spool");
	if (fcntl(fileno(spool.get()), F_SETFD, FD_CLOEXEC) != 0) SpoolError("set overlay spool close-on-exec");
}

void CheckpointOverlay::CheckHealthy() const {
	if (poisoned) throw std::runtime_error("overlay requires discard after failed scratch mutation");
}


uint64_t CheckpointOverlay::Size() const {
	CheckHealthy();
	return size;
}

std::string CheckpointOverlay::ReadBlock(BlockId id) const {
	const auto it = staged.find(id);
	if (it != staged.end()) {
		std::string result(static_cast<size_t>(base.block_size), '\0');
		ScratchIO(fileno(spool.get()), result.data(), result.size(), it->second, false);
		return result;
	}
	const auto offset = id * base.block_size;
	if (offset >= base_visible) {
		return std::string(static_cast<size_t>(base.block_size), '\0');
	}
	auto result = manifest.Read(base.manifest, id).value();
	const auto visible = std::min<uint64_t>(base.block_size, base_visible - offset);
	if (visible < base.block_size) {
		std::fill(result.begin() + static_cast<size_t>(visible), result.end(), '\0');
	}
	return result;
}

void CheckpointOverlay::StageBlock(BlockId id, const std::string &block) {
	if (block.size() != base.block_size) throw std::runtime_error("invalid overlay block length");
	auto it = staged.find(id);
	if (it == staged.end()) {
		uint64_t slot;
		if (!free_slots.empty()) {
			slot = free_slots.back();
			free_slots.pop_back();
		} else {
			if (next_slot > MAX_FILE_SIZE - base.block_size) throw std::runtime_error("overlay spool exceeds file range");
			slot = next_slot;
			next_slot += base.block_size;
		}
		it = staged.emplace(id, slot).first;
	}
	// pwrite does not mutate its buffer; ScratchIO also serves pread.
	ScratchIO(fileno(spool.get()), const_cast<char *>(block.data()), block.size(), it->second, true);
}

std::string CheckpointOverlay::Read(uint64_t offset, size_t length) const {
	CheckHealthy();
	if (offset > size || length > size - offset) {
		throw std::runtime_error("overlay read outside file bounds");
	}
	std::string result;
	result.reserve(length);
	while (length) {
		if (offset < CHECKPOINT_HEADER_SIZE) {
			const auto amount = std::min<uint64_t>(length, CHECKPOINT_HEADER_SIZE - offset);
			result.append(header, static_cast<size_t>(offset), static_cast<size_t>(amount));
			offset += amount;
			length -= static_cast<size_t>(amount);
		} else {
			const auto position = offset - CHECKPOINT_HEADER_SIZE;
			const auto within = position % base.block_size;
			const auto amount = std::min<uint64_t>(length, base.block_size - within);
			const auto block = ReadBlock(position / base.block_size);
			result.append(block, static_cast<size_t>(within), static_cast<size_t>(amount));
			offset += amount;
			length -= static_cast<size_t>(amount);
		}
	}
	return result;
}

void CheckpointOverlay::Write(uint64_t offset, const std::string &bytes) {
	CheckHealthy();
	if (offset > MAX_FILE_SIZE || bytes.size() > MAX_FILE_SIZE - offset) {
		throw std::runtime_error("overlay write outside supported file range");
	}
	if (bytes.empty()) return;
	const auto end = offset + bytes.size();
	// Scratch updates are mutable and may fail mid-write. Fail closed by
	// invalidating this working copy; no archive ref or object was mutated.
	try {
		size_t consumed = 0;
		while (consumed < bytes.size()) {
			if (offset < CHECKPOINT_HEADER_SIZE) {
				const auto amount = static_cast<size_t>(std::min<uint64_t>(bytes.size() - consumed, CHECKPOINT_HEADER_SIZE - offset));
				header.replace(static_cast<size_t>(offset), amount, bytes, consumed, amount);
				consumed += amount;
				offset += amount;
			} else {
				const auto position = offset - CHECKPOINT_HEADER_SIZE;
				const auto id = position / base.block_size;
				const auto within = static_cast<size_t>(position % base.block_size);
				const auto amount = std::min(bytes.size() - consumed, static_cast<size_t>(base.block_size) - within);
				auto block = ReadBlock(id);
				if (block.compare(within, amount, bytes, consumed, amount) != 0) {
					block.replace(within, amount, bytes, consumed, amount);
					StageBlock(id, block);
				}
				consumed += amount;
				offset += amount;
			}
		}
		size = std::max(size, end);
	} catch (...) {
		poisoned = true;
		throw;
	}
}

void CheckpointOverlay::Truncate(uint64_t next_size) {
	CheckHealthy();
	CheckSize(next_size);
	try {
		if (next_size < size) {
			const auto data_bytes = next_size - CHECKPOINT_HEADER_SIZE;
			const auto retained = BlocksFor(data_bytes, base.block_size);
			const auto within = data_bytes % base.block_size;
			if (within && staged.count(retained - 1)) {
				auto block = ReadBlock(retained - 1);
				std::fill(block.begin() + static_cast<size_t>(within), block.end(), '\0');
				StageBlock(retained - 1, block);
			}
			auto tail = staged.lower_bound(retained);
			for (auto it = tail; it != staged.end(); ++it) free_slots.push_back(it->second);
			staged.erase(tail, staged.end());
			base_visible = std::min(base_visible, data_bytes);
		}
		size = next_size;
	} catch (...) {
		poisoned = true;
		throw;
	}
}

Hash CheckpointOverlay::Seal() {
	CheckHealthy();
	// Native headers are authoritative. Validate before storing descriptor
	// or manifest nodes, and intentionally forbid changing allocation size.
	auto descriptor = InspectCheckpointHeader(header, size);
	if (descriptor.block_size != base.block_size) {
		throw std::runtime_error("overlay cannot change native block size");
	}
	const auto count = (size - CHECKPOINT_HEADER_SIZE) / base.block_size;
	const auto base_count = (base.file_size - CHECKPOINT_HEADER_SIZE) / base.block_size;
	const auto intact = base_visible / base.block_size;
	auto root = base.manifest;
	// Preserve untouched complete base blocks by identity. Materialize holes
	// and the partial retained base block only when sealing a dense image.
	for (uint64_t id = intact; id < count; ++id) {
		if (!staged.count(id)) {
			root = manifest.Write(root, id, ReadBlock(id));
		}
	}
	for (const auto &entry : staged) {
		root = manifest.Write(root, entry.first, ReadBlock(entry.first));
	}
	for (uint64_t id = count; id < base_count; ++id) {
		root = manifest.Erase(root, id);
	}
	descriptor.header = store.PutChunk(header);
	descriptor.manifest = std::move(root);
	return store.PutCheckpoint(descriptor);
}

Hash CheckpointOverlay::Publish(const std::string &branch, const std::optional<Hash> &expected,
                               uint64_t timestamp, const std::string &author, const std::string &message) {
	CheckHealthy();
	if (expected && *expected != base_commit) {
		throw std::runtime_error("publication expectation must equal overlay base commit");
	}
	if (store.Head(branch) != expected) {
		throw std::runtime_error("stale branch expectation");
	}
	const auto checkpoint = Seal();
	const auto commit = store.PutCommit({checkpoint, {base_commit}, timestamp, author, message});
	store.Advance(branch, expected, commit);
	return commit;
}
} // namespace duckdb_vcs
