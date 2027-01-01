#include "checkpoint_archive.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace duckdb_vcs {
namespace {

[[noreturn]] void IoError(const char *operation) {
	const auto err = errno;
	throw std::runtime_error(std::string(operation) + ": " + std::strerror(err));
}
class File {
public:
	explicit File(int fd) : fd(fd) {
		if (fd < 0) {
			IoError("open checkpoint file");
		}
	}
	~File() {
		close(fd);
	}
	File(const File &) = delete;
	File &operator=(const File &) = delete;
	int fd;
};
struct stat Stat(int fd) {
	struct stat info {};
	if (fstat(fd, &info) != 0) {
		IoError("stat checkpoint file");
	}
	if (!S_ISREG(info.st_mode) || info.st_size < 0) {
		throw std::runtime_error("checkpoint is not a regular file");
	}
	return info;
}
void NoWal(const std::string &path) {
	for (const auto &suffix : {".wal", ".checkpoint.wal", ".wal.checkpoint", ".wal.recovery"}) {
		struct stat info {};
		if (lstat((path + suffix).c_str(), &info) == 0) {
			throw std::runtime_error("checkpoint WAL sidecar exists; close and checkpoint database first");
		}
		if (errno != ENOENT) {
			IoError("inspect checkpoint WAL");
		}
	}
}
std::string ReadAt(int fd, uint64_t offset, size_t length) {
	std::string data(length, '\0');
	size_t done = 0;
	while (done < length) {
		auto n = pread(fd, &data[done], length - done, static_cast<off_t>(offset + done));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0) {
			IoError("read checkpoint");
		}
		if (!n) {
			throw std::runtime_error("checkpoint shortened during capture");
		}
		done += static_cast<size_t>(n);
	}
	return data;
}
void Write(int fd, const std::string &bytes) {
	size_t done = 0;
	while (done < bytes.size()) {
		auto n = write(fd, bytes.data() + done, bytes.size() - done);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0) {
			IoError("write checkpoint");
		}
		if (!n) {
			throw std::runtime_error("short checkpoint write");
		}
		done += static_cast<size_t>(n);
	}
}
void Sync(int fd) {
	while (fsync(fd) != 0) {
		if (errno != EINTR) {
			IoError("sync checkpoint");
		}
	}
}
bool SameFile(const struct stat &a, const struct stat &b) {
	return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size &&
	       a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
	       a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}
} // namespace

CheckpointArchive::CheckpointArchive(Store &store) : store(store), manifest(store) {
}

Hash CheckpointArchive::Capture(const std::string &path, const std::optional<Hash> &prior) {
	NoWal(path);
	File source(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
	// DuckDB local file locking uses POSIX advisory locks. The caller must
	// still supply a closed, quiescent database (noncooperating writers are unsupported).
	struct flock lock {};
	lock.l_type = F_RDLCK;
	lock.l_whence = SEEK_SET;
	if (fcntl(source.fd, F_SETLK, &lock) != 0) {
		IoError("lock checkpoint source");
	}
	const auto before = Stat(source.fd);
	const auto file_size = static_cast<uint64_t>(before.st_size);
	if (file_size < CHECKPOINT_HEADER_SIZE) {
		throw std::runtime_error("checkpoint is shorter than native headers");
	}
	const auto header = ReadAt(source.fd, 0, CHECKPOINT_HEADER_SIZE);
	auto descriptor = InspectCheckpointHeader(header, file_size);
	descriptor.header = store.PutChunk(header);
	descriptor.manifest = manifest.Empty();
	uint64_t old_count = 0;
	if (prior) {
		const auto previous = store.GetCheckpoint(*prior);
		if (previous.block_size == descriptor.block_size) {
			descriptor.manifest = previous.manifest;
			old_count = (previous.file_size - CHECKPOINT_HEADER_SIZE) / previous.block_size;
		}
	}
	const auto count = (file_size - CHECKPOINT_HEADER_SIZE) / descriptor.block_size;
	for (uint64_t id = 0; id < count; ++id) {
		auto block = ReadAt(source.fd, CHECKPOINT_HEADER_SIZE + id * descriptor.block_size,
		                    static_cast<size_t>(descriptor.block_size));
		descriptor.manifest = manifest.Write(descriptor.manifest, id, block);
	}
	for (uint64_t id = count; id < old_count; ++id) {
		descriptor.manifest = manifest.Erase(descriptor.manifest, id);
	}
	NoWal(path);
	struct stat named {};
	if (stat(path.c_str(), &named) != 0 || !SameFile(before, named) ||
	    !SameFile(before, Stat(source.fd)) || ReadAt(source.fd, 0, CHECKPOINT_HEADER_SIZE) != header) {
		throw std::runtime_error("checkpoint source changed during capture");
	}
	return store.PutCheckpoint(descriptor);
}

std::string CheckpointArchive::Read(const Hash &checkpoint, uint64_t offset, size_t length) const {
	const auto descriptor = store.GetCheckpoint(checkpoint);
	if (offset > descriptor.file_size || length > descriptor.file_size - offset) {
		throw std::runtime_error("checkpoint read outside file bounds");
	}
	std::string result;
	result.reserve(length);
	while (length > 0) {
		std::string bytes;
		size_t within;
		if (offset < CHECKPOINT_HEADER_SIZE) {
			bytes = store.GetChunk(descriptor.header);
			within = static_cast<size_t>(offset);
		} else {
			const auto position = offset - CHECKPOINT_HEADER_SIZE;
			bytes = manifest.Read(descriptor.manifest, position / descriptor.block_size).value();
			within = static_cast<size_t>(position % descriptor.block_size);
		}
		const auto amount = std::min(length, bytes.size() - within);
		result.append(bytes, within, amount);
		offset += amount;
		length -= amount;
	}
	return result;
}

void CheckpointArchive::Restore(const Hash &checkpoint, const std::string &path) const {
	const auto descriptor = store.GetCheckpoint(checkpoint);
	NoWal(path);
	// Write to a private sibling, then publish without replacing an existing file.
	std::string temporary = path + ".vcs-XXXXXX";
	File out(mkstemp(&temporary[0]));
	try {
		Write(out.fd, store.GetChunk(descriptor.header));
		const auto count = (descriptor.file_size - CHECKPOINT_HEADER_SIZE) / descriptor.block_size;
		for (uint64_t id = 0; id < count; ++id) {
			Write(out.fd, manifest.Read(descriptor.manifest, id).value());
		}
		Sync(out.fd);
		NoWal(path);
		if (link(temporary.c_str(), path.c_str()) != 0) {
			IoError("publish checkpoint (destination must not exist)");
		}
		if (unlink(temporary.c_str()) != 0) {
			IoError("remove checkpoint staging file");
		}
		auto parent = std::filesystem::path(path).parent_path();
		if (parent.empty()) {
			parent = ".";
		}
		File directory(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
		Sync(directory.fd);
	} catch (...) {
		unlink(temporary.c_str());
		throw;
	}
}
} // namespace duckdb_vcs
