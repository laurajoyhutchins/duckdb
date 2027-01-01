#include "store.hpp"

#include <openssl/evp.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace duckdb_vcs {
namespace {

constexpr uint64_t MAX_RECORD = 64 * 1024 * 1024;
constexpr size_t DIGEST_SIZE = 32;
constexpr size_t HASH_SIZE = 64;
const std::string FILE_MAGIC = "DVCSM0\r\n";
const std::string RECORD_MAGIC = "OBJ1";
constexpr size_t HEADER_SIZE = 4 + 8 + DIGEST_SIZE;

[[noreturn]] void Fail(const std::string &message) {
	throw std::runtime_error(message);
}
[[noreturn]] void IoError(const char *operation) {
	const auto err = errno;
	Fail(std::string(operation) + ": " + std::strerror(err));
}
std::string Digest(const std::string &bytes) {
	std::array<unsigned char, DIGEST_SIZE> result {};
	unsigned int length = 0;
	if (EVP_Digest(bytes.data(), bytes.size(), result.data(), &length, EVP_sha256(), nullptr) != 1 ||
	    length != result.size()) {
		Fail("SHA-256 failed");
	}
	return std::string(reinterpret_cast<const char *>(result.data()), result.size());
}
Hash Id(const std::string &bytes) {
	const auto digest = Digest(bytes);
	const char *hex = "0123456789abcdef";
	Hash result;
	for (unsigned char c : digest) {
		result += hex[c >> 4];
		result += hex[c & 15];
	}
	return result;
}
void U64(std::string &out, uint64_t value) {
	for (unsigned i = 0; i < 8; ++i) {
		out += static_cast<char>((value >> (i * 8)) & 255);
	}
}
void String(std::string &out, const std::string &value) {
	if (value.size() > MAX_RECORD || out.size() > MAX_RECORD - value.size() ||
	    out.size() + value.size() > MAX_RECORD - 8) {
		Fail("record too large");
	}
	U64(out, value.size());
	out += value;
}

class Reader {
public:
	explicit Reader(const std::string &data) : data(data) {
	}
	std::string Take(size_t count) {
		if (count > data.size() - position) {
			Fail("truncated object encoding");
		}
		auto result = data.substr(position, count);
		position += count;
		return result;
	}
	uint64_t Number() {
		const auto bytes = Take(8);
		uint64_t result = 0;
		for (unsigned i = 0; i < 8; ++i) {
			result |= uint64_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
		}
		return result;
	}
	std::string Field() {
		const auto count = Number();
		if (count > MAX_RECORD || count > data.size() - position) {
			Fail("invalid field length");
		}
		return Take(static_cast<size_t>(count));
	}
	void End() {
		if (position != data.size()) {
			Fail("trailing object bytes");
		}
	}
private:
	const std::string &data;
	size_t position = 0;
};

bool ValidHash(const Hash &id) {
	return id.size() == HASH_SIZE && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}
bool ValidBranch(const std::string &name) {
	return !name.empty() && name.size() <= 255 &&
	       name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./") ==
	           std::string::npos;
}
std::string EncodeCommit(const Commit &commit) {
	std::string record = "C";
	String(record, commit.root);
	U64(record, commit.parents.size());
	for (const auto &parent : commit.parents) {
		String(record, parent);
	}
	U64(record, commit.timestamp);
	String(record, commit.author);
	String(record, commit.message);
	return record;
}
Commit DecodeCommit(Reader &reader) {
	Commit result;
	result.root = reader.Field();
	const auto count = reader.Number();
	if (count > 8) {
		Fail("too many parents");
	}
	for (uint64_t i = 0; i < count; ++i) {
		result.parents.push_back(reader.Field());
	}
	result.timestamp = reader.Number();
	result.author = reader.Field();
	result.message = reader.Field();
	reader.End();
	return result;
}
void Sync(int fd) {
	while (fsync(fd) != 0) {
		if (errno != EINTR) {
			IoError("fsync");
		}
	}
}
void WriteAll(int fd, const std::string &bytes) {
	size_t done = 0;
	while (done < bytes.size()) {
		auto n = write(fd, bytes.data() + done, bytes.size() - done);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0) {
			IoError("write");
		}
		if (!n) {
			Fail("short write");
		}
		done += static_cast<size_t>(n);
	}
}
std::string ReadAt(int fd, uint64_t offset, size_t count) {
	std::string result(count, '\0');
	size_t done = 0;
	while (done < count) {
		auto n = pread(fd, &result[done], count - done, static_cast<off_t>(offset + done));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0) {
			IoError("pread");
		}
		if (!n) {
			Fail("unexpected EOF");
		}
		done += static_cast<size_t>(n);
	}
	return result;
}
void SyncParent(const std::string &path) {
	auto parent = std::filesystem::path(path).parent_path();
	if (parent.empty()) {
		parent = ".";
	}
	const auto dir = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0) {
		IoError("open parent directory");
	}
	try {
		Sync(dir);
	} catch (...) {
		close(dir);
		throw;
	}
	close(dir);
}
} // namespace

Store::Store(const std::string &path) {
	fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		IoError("open store");
	}
	try {
		struct stat info {};
		if (fstat(fd, &info) != 0) {
			IoError("stat store");
		}
		if (!S_ISREG(info.st_mode)) {
			Fail("store is not a regular file");
		}
		if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
			IoError("lock store");
		}
		if (fstat(fd, &info) != 0) {
			IoError("stat locked store");
		}
		if (info.st_size == 0) {
			WriteAll(fd, FILE_MAGIC);
			Sync(fd);
		}
		Recover();
		SyncParent(path);
	} catch (...) {
		close(fd);
		fd = -1;
		throw;
	}
}
Store::~Store() {
	if (fd >= 0) {
		close(fd);
	}
}
void Store::CheckHealthy() const {
	if (poisoned) {
		Fail("store requires reopen after failed append");
	}
}
void Store::Recover() {
	struct stat info {};
	if (fstat(fd, &info) != 0) {
		IoError("stat store");
	}
	const auto size = static_cast<uint64_t>(info.st_size);
	if (size < FILE_MAGIC.size() || ReadAt(fd, 0, FILE_MAGIC.size()) != FILE_MAGIC) {
		Fail("unknown or incomplete store header");
	}
	uint64_t offset = FILE_MAGIC.size();
	while (offset < size) {
		// Only an incomplete final frame is discarded. Complete corrupt frames fail closed.
		if (size - offset < HEADER_SIZE) {
			break;
		}
		const auto header = ReadAt(fd, offset, HEADER_SIZE);
		const auto prefix = header.substr(0, 12);
		if (prefix.substr(0, 4) != RECORD_MAGIC || Digest(prefix) != header.substr(12)) {
			Fail("invalid frame header");
		}
		const auto length_bytes = prefix.substr(4);
		Reader reader(length_bytes);
		const auto length = reader.Number();
		if (!length || length > MAX_RECORD) {
			Fail("invalid frame length");
		}
		const auto frame_size = HEADER_SIZE + length + DIGEST_SIZE;
		if (size - offset < frame_size) {
			break;
		}
		const auto record = ReadAt(fd, offset + HEADER_SIZE, static_cast<size_t>(length));
		if (Digest(record) != ReadAt(fd, offset + HEADER_SIZE + length, DIGEST_SIZE)) {
			Fail("frame checksum mismatch");
		}
		Apply(record);
		offset += frame_size;
	}
	if (offset != size) {
		if (ftruncate(fd, static_cast<off_t>(offset)) != 0) {
			IoError("truncate incomplete tail");
		}
		Sync(fd);
	}
}
void Store::Append(const std::string &record) {
	CheckHealthy();
	if (record.empty() || record.size() > MAX_RECORD) {
		Fail("record too large or empty");
	}
	std::string header = RECORD_MAGIC;
	U64(header, record.size());
	header += Digest(header);
	const auto checksum = Digest(record);
	try {
		if (lseek(fd, 0, SEEK_END) < 0) {
			IoError("seek store");
		}
		WriteAll(fd, header);
		WriteAll(fd, record);
		WriteAll(fd, checksum);
		Sync(fd);
		Apply(record);
	} catch (...) {
		poisoned = true;
		throw;
	}
}
void Store::CheckCommit(const Commit &commit) const {
	if (!ValidHash(commit.root) || chunks.count(commit.root) != 1 || commit.parents.size() > 8) {
		Fail("invalid commit root or parent count");
	}
	std::map<Hash, bool> seen;
	for (const auto &parent : commit.parents) {
		if (!ValidHash(parent) || commits.count(parent) != 1 || !seen.emplace(parent, true).second) {
			Fail("invalid, missing or duplicate parent");
		}
	}
}
void Store::CheckRef(const std::string &branch, const std::optional<Hash> &expected, const Hash &next) const {
	if (!ValidBranch(branch) || !ValidHash(next) || commits.count(next) != 1) {
		Fail("invalid branch or target commit");
	}
	const auto it = refs.find(branch);
	if ((!expected && it != refs.end()) ||
	    (expected && (it == refs.end() || it->second != *expected))) {
		Fail("stale branch expectation");
	}
}
void Store::Apply(const std::string &record) {
	Reader reader(record);
	const auto kind = reader.Take(1);
	if (kind == "B") {
		const auto id = Id(record);
		const auto bytes = record.substr(1);
		auto result = chunks.emplace(id, bytes);
		if (!result.second && result.first->second != bytes) {
			Fail("chunk hash collision");
		}
	} else if (kind == "C") {
		auto commit = DecodeCommit(reader);
		CheckCommit(commit);
		const auto id = Id(record);
		auto result = commits.emplace(id, commit);
		if (!result.second && EncodeCommit(result.first->second) != record) {
			Fail("commit hash collision");
		}
	} else if (kind == "R") {
		const auto branch = reader.Field();
		const auto prior = reader.Field();
		const auto next = reader.Field();
		reader.End();
		const auto expected = prior.empty() ? std::nullopt : std::optional<Hash>(prior);
		CheckRef(branch, expected, next);
		refs[branch] = next;
	} else {
		Fail("unknown record type");
	}
}
Hash Store::PutChunk(const std::string &bytes) {
	CheckHealthy();
	if (bytes.size() >= MAX_RECORD) {
		Fail("chunk too large");
	}
	const auto record = "B" + bytes;
	const auto id = Id(record);
	const auto it = chunks.find(id);
	if (it != chunks.end()) {
		if (it->second != bytes) {
			Fail("chunk hash collision");
		}
	} else {
		Append(record);
	}
	return id;
}
std::string Store::GetChunk(const Hash &id) const {
	CheckHealthy();
	return chunks.at(id);
}
Hash Store::PutCommit(const Commit &commit) {
	CheckHealthy();
	CheckCommit(commit);
	const auto record = EncodeCommit(commit);
	const auto id = Id(record);
	const auto it = commits.find(id);
	if (it != commits.end()) {
		if (EncodeCommit(it->second) != record) {
			Fail("commit hash collision");
		}
	} else {
		Append(record);
	}
	return id;
}
Commit Store::GetCommit(const Hash &id) const {
	CheckHealthy();
	return commits.at(id);
}
std::optional<Hash> Store::Head(const std::string &branch) const {
	CheckHealthy();
	const auto it = refs.find(branch);
	return it == refs.end() ? std::nullopt : std::optional<Hash>(it->second);
}
void Store::Advance(const std::string &branch, const std::optional<Hash> &expected, const Hash &next) {
	CheckHealthy();
	CheckRef(branch, expected, next);
	std::string record = "R";
	String(record, branch);
	String(record, expected.value_or(""));
	String(record, next);
	Append(record);
}
size_t Store::ChunkCount() const {
	CheckHealthy();
	return chunks.size();
}
size_t Store::CommitCount() const {
	CheckHealthy();
	return commits.size();
}
} // namespace duckdb_vcs
