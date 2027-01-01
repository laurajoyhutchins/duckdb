#include "versioned_file_system.hpp"
#include "checkpoint_archive.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>

namespace duckdb_vcs {
namespace {
using namespace duckdb;

constexpr std::string_view SCHEME = "vcs://";
constexpr std::string_view PREFIX = "vcs://archive/";
constexpr std::string_view SUFFIX = ".duckdb";
constexpr size_t HASH_LENGTH = 64;

std::optional<Hash> ParseCommit(const string &path) {
	if (path.size() != PREFIX.size() + HASH_LENGTH + SUFFIX.size() ||
	    path.compare(0, PREFIX.size(), PREFIX) || path.compare(PREFIX.size() + HASH_LENGTH, SUFFIX.size(), SUFFIX)) {
		return std::nullopt;
	}
	auto commit = path.substr(PREFIX.size(), HASH_LENGTH);
	if (commit.find_first_not_of("0123456789abcdef") != string::npos) {
		return std::nullopt;
	}
	return commit;
}

[[noreturn]] void ReadOnly() {
	throw PermissionException("versioned checkpoint filesystem is read-only");
}

struct VersionedHandle : FileHandle {
	VersionedHandle(BaseFileSystem &fs, const string &path, FileOpenFlags flags, Hash commit, Hash root, uint64_t size)
	    : FileHandle(fs, path, flags), commit(std::move(commit)), root(std::move(root)), size(size) {
	}
	void Close() override {
		closed.store(true);
	}
	void CheckOpen() const {
		if (closed.load()) {
			throw IOException("versioned checkpoint handle is closed");
		}
	}
	const Hash commit;
	const Hash root;
	const uint64_t size;
	std::atomic<bool> closed {false};
	std::mutex cursor_lock;
	idx_t cursor = 0;
};

class VersionedFileSystem : public BaseFileSystem {
public:
	explicit VersionedFileSystem(const std::string &path) : store(path, StoreAccess::READ_ONLY), archive(store) {
	}
	std::string GetName() const override {
		return "VersionedCheckpointFileSystem";
	}
	bool CanHandleFile(const string &path) override {
		return path.compare(0, SCHEME.size(), SCHEME) == 0;
	}
	string CanonicalizePath(Context &, const string &path) override {
		return path;
	}
	bool CanSeek() override {
		return true;
	}
	bool OnDiskFile(FileHandle &handle) override {
		handle.Cast<VersionedHandle>().CheckOpen();
		return true;
	}
	bool DirectoryExists(Context &, const string &) override {
		return false;
	}
	bool FileExists(Context &, const string &path) override {
		return Resolve(path).has_value();
	}
	unique_ptr<FileHandle> OpenFile(Context &, const string &path, FileOpenFlags flags) override {
		if (!flags.OpenForReading() || flags.OpenForWriting() || flags.CreateFileIfNotExists() ||
		    flags.OverwriteExistingFile() || flags.ExclusiveCreate() || flags.OpenForAppending() ||
		    flags.CreatePrivateFile() || flags.Lock() == FileLockType::WRITE_LOCK) {
			ReadOnly();
		}
		if (flags.DirectIO() || !flags.Compression().IsUncompressed()) {
			throw IOException("versioned checkpoints support uncompressed buffered reads only");
		}
		auto revision = Resolve(path);
		if (!revision) {
			if (flags.ReturnNullIfNotExists()) {
				return nullptr;
			}
			throw IOException("unknown versioned checkpoint path: %s", path);
		}
		return make_uniq<VersionedHandle>(*this, path, flags, std::move(revision->commit),
		                                  std::move(revision->root), revision->size);
	}
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		auto &version = handle.Cast<VersionedHandle>();
		version.CheckOpen();
		if (nr_bytes < 0 || location > version.size || static_cast<uint64_t>(nr_bytes) > version.size - location ||
		    static_cast<uint64_t>(nr_bytes) > std::numeric_limits<size_t>::max()) {
			throw IOException("versioned checkpoint read outside file bounds");
		}
		if (nr_bytes == 0) {
			return;
		}
		try {
			const auto bytes = archive.Read(version.root, location, static_cast<size_t>(nr_bytes));
			std::memcpy(buffer, bytes.data(), bytes.size());
		} catch (const std::exception &error) {
			throw IOException("versioned checkpoint read failed: %s", error.what());
		}
	}
	int64_t Read(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		auto &version = handle.Cast<VersionedHandle>();
		std::lock_guard<std::mutex> lock(version.cursor_lock);
		version.CheckOpen();
		if (nr_bytes < 0) {
			throw IOException("negative versioned checkpoint read length");
		}
		if (version.cursor >= version.size) {
			return 0;
		}
		const auto count = std::min<uint64_t>(static_cast<uint64_t>(nr_bytes), version.size - version.cursor);
		Read(handle, buffer, static_cast<int64_t>(count), version.cursor);
		version.cursor += count;
		return static_cast<int64_t>(count);
	}
	void Seek(FileHandle &handle, idx_t location) override {
		auto &version = handle.Cast<VersionedHandle>();
		std::lock_guard<std::mutex> lock(version.cursor_lock);
		version.CheckOpen();
		version.cursor = location;
	}
	idx_t SeekPosition(FileHandle &handle) override {
		auto &version = handle.Cast<VersionedHandle>();
		std::lock_guard<std::mutex> lock(version.cursor_lock);
		version.CheckOpen();
		return version.cursor;
	}
	int64_t GetFileSize(FileHandle &handle) override {
		auto &version = handle.Cast<VersionedHandle>();
		version.CheckOpen();
		return static_cast<int64_t>(version.size);
	}
	FileType GetFileType(FileHandle &handle) override {
		handle.Cast<VersionedHandle>().CheckOpen();
		return FileType::FILE_TYPE_REGULAR;
	}
	timestamp_t GetLastModifiedTime(FileHandle &handle) override {
		handle.Cast<VersionedHandle>().CheckOpen();
		return timestamp_t::ninfinity();
	}
	string GetVersionTag(FileHandle &handle) override {
		auto &version = handle.Cast<VersionedHandle>();
		version.CheckOpen();
		return version.commit;
	}
	void Write(FileHandle &, void *, int64_t, idx_t) override {
		ReadOnly();
	}
	int64_t Write(FileHandle &, void *, int64_t) override {
		ReadOnly();
	}
	void Truncate(FileHandle &, int64_t) override {
		ReadOnly();
	}
	void RemoveFile(Context &, const string &) override {
		ReadOnly();
	}
	void MoveFile(Context &, const string &, const string &) override {
		ReadOnly();
	}
	void FileSync(FileHandle &handle) override {
		// Read-only handle: no buffered or staged changes to flush.
		handle.Cast<VersionedHandle>().CheckOpen();
	}

private:
	struct Revision {
		Hash commit;
		Hash root;
		uint64_t size;
	};
	std::optional<Revision> Resolve(const string &path) const {
		auto commit = ParseCommit(path);
		if (!commit) {
			return std::nullopt;
		}
		try {
			const auto record = store.GetCommit(*commit);
			const auto checkpoint = store.GetCheckpoint(record.root);
			if (checkpoint.file_size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
				throw IOException("versioned checkpoint size exceeds native file range");
			}
			return Revision {std::move(*commit), record.root, checkpoint.file_size};
		} catch (const std::out_of_range &) {
			return std::nullopt;
		} catch (const std::exception &error) {
			throw IOException("invalid versioned checkpoint: %s", error.what());
		}
	}
	Store store;
	CheckpointArchive archive;
};
} // namespace

duckdb::unique_ptr<duckdb::BaseFileSystem> MakeVersionedFileSystem(const std::string &archive_path) {
	return duckdb::make_uniq<VersionedFileSystem>(archive_path);
}
} // namespace duckdb_vcs
