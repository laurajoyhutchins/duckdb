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
// Canonical encoding: type M, depth, little-endian occupancy bitmap, then
// fixed-width ASCII child IDs in ascending slot order.
std::string EncodeNode(const ManifestNode &node) {
	uint16_t bitmap = 0;
	for (size_t i = 0; i < node.children.size(); ++i) {
		if (node.children[i]) {
			bitmap |= static_cast<uint16_t>(1u << i);
		}
	}
	std::string record = "M";
	record += static_cast<char>(node.depth);
	record += static_cast<char>(bitmap & 255);
	record += static_cast<char>(bitmap >> 8);
	for (const auto &child : node.children) {
		if (child) {
			record += *child;
		}
	}
	return record;
}
ManifestNode DecodeNode(Reader &reader) {
	ManifestNode node;
	node.depth = static_cast<uint8_t>(reader.Take(1)[0]);
	const auto bitmap_bytes = reader.Take(2);
	const auto bitmap = static_cast<uint16_t>(static_cast<unsigned char>(bitmap_bytes[0])) |
	                    static_cast<uint16_t>(static_cast<unsigned char>(bitmap_bytes[1]) << 8);
	for (size_t i = 0; i < node.children.size(); ++i) {
		if (bitmap & (1u << i)) {
			node.children[i] = reader.Take(HASH_SIZE);
		}
	}
	reader.End();
	return node;
}
std::string EncodeCheckpoint(const CheckpointDescriptor &checkpoint) {
	std::string record = "D";
	String(record, checkpoint.header);
	String(record, checkpoint.manifest);
	U64(record, checkpoint.file_size);
	U64(record, checkpoint.block_size);
	U64(record, checkpoint.native_block_count);
	U64(record, checkpoint.iteration);
	U64(record, checkpoint.metadata_root);
	U64(record, checkpoint.free_list);
	U64(record, checkpoint.active_header);
	U64(record, checkpoint.main_version);
	U64(record, checkpoint.storage_version);
	return record;
}
CheckpointDescriptor DecodeCheckpoint(Reader &reader) {
	CheckpointDescriptor result;
	result.header = reader.Field();
	result.manifest = reader.Field();
	result.file_size = reader.Number();
	result.block_size = reader.Number();
	result.native_block_count = reader.Number();
	result.iteration = reader.Number();
	result.metadata_root = reader.Number();
	result.free_list = reader.Number();
	result.active_header = reader.Number();
	result.main_version = reader.Number();
	result.storage_version = reader.Number();
	reader.End();
	return result;
}
uint64_t LoadLE(const std::string &bytes, size_t offset) {
	uint64_t result = 0;
	for (unsigned i = 0; i < 8; ++i) {
		result |= uint64_t(static_cast<unsigned char>(bytes.at(offset + i))) << (8 * i);
	}
	return result;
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

CheckpointDescriptor InspectCheckpointHeader(const std::string &header, uint64_t file_size) {
	if (header.size() != CHECKPOINT_HEADER_SIZE || file_size < CHECKPOINT_HEADER_SIZE ||
	    header.substr(8, 4) != "DUCK") {
		Fail("invalid native DuckDB header");
	}
	// DuckDB 2.x unencrypted header layout; see native storage_info.hpp and
	// single_file_block_manager.cpp. Restrict to the modern layout explicitly.
	if (LoadLE(header, 20) & 1) {
		Fail("encrypted native checkpoints are unsupported");
	}
	CheckpointDescriptor result;
	result.main_version = LoadLE(header, 12);
	if (result.main_version != 999) {
		Fail("unsupported native main header version");
	}
	// Native DuckDB Checksum() for a length divisible by eight; header
	// payload is 4088 bytes. This is independent of the archive SHA-256.
	for (size_t offset = 0; offset < CHECKPOINT_HEADER_SIZE; offset += 4096) {
		uint64_t sum = 5381;
		for (size_t at = offset + 8; at < offset + 4096; at += 8) {
			sum ^= LoadLE(header, at) * UINT64_C(0xbf58476d1ce4e5b9);
		}
		if (sum != LoadLE(header, offset)) {
			Fail("native header checksum mismatch");
		}
	}
	result.active_header = LoadLE(header, 4096 + 8) > LoadLE(header, 8192 + 8) ? 1 : 2;
	const auto at = result.active_header * 4096;
	result.iteration = LoadLE(header, at + 8);
	result.metadata_root = LoadLE(header, at + 16);
	result.free_list = LoadLE(header, at + 24);
	result.native_block_count = LoadLE(header, at + 32);
	result.block_size = LoadLE(header, at + 40);
	result.storage_version = LoadLE(header, at + 56);
	result.file_size = file_size;
	if (result.block_size < 16384 || result.block_size > 262144 ||
	    (result.block_size & (result.block_size - 1)) != 0 ||
	    (file_size - CHECKPOINT_HEADER_SIZE) % result.block_size != 0 ||
	    result.native_block_count > (file_size - CHECKPOINT_HEADER_SIZE) / result.block_size) {
		Fail("invalid native checkpoint geometry");
	}
	// These pointers encode the physical block ID in their low 56 bits.
	for (auto pointer : {result.metadata_root, result.free_list}) {
		if (pointer != UINT64_MAX && (pointer & UINT64_C(0x00ffffffffffffff)) >= result.native_block_count) {
			Fail("native metadata pointer outside block count");
		}
	}
	return result;
}

Store::Store(const std::string &path, StoreAccess access) : access(access) {
	const bool readonly = access == StoreAccess::READ_ONLY;
	const int flags = readonly ? O_RDONLY | O_NONBLOCK : O_RDWR | O_CREAT;
	fd = open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW, 0600);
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
		if (flock(fd, (readonly ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
			IoError("lock store");
		}
		if (fstat(fd, &info) != 0) {
			IoError("stat locked store");
		}
		if (!readonly && info.st_size == 0) {
			WriteAll(fd, FILE_MAGIC);
			Sync(fd);
		}
		Recover();
		if (!readonly) {
			SyncParent(path);
		}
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
void Store::CheckWritable() const {
	CheckHealthy();
	if (access == StoreAccess::READ_ONLY) {
		Fail("store is read-only");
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
		Apply(record, offset + HEADER_SIZE);
		offset += frame_size;
	}
	if (offset != size) {
		if (access == StoreAccess::READ_ONLY) {
			Fail("incomplete tail: reopen with a writer to recover");
		}
		if (ftruncate(fd, static_cast<off_t>(offset)) != 0) {
			IoError("truncate incomplete tail");
		}
		Sync(fd);
	}
}
void Store::Append(const std::string &record) {
	CheckWritable();
	if (record.empty() || record.size() > MAX_RECORD) {
		Fail("record too large or empty");
	}
	std::string header = RECORD_MAGIC;
	U64(header, record.size());
	header += Digest(header);
	const auto checksum = Digest(record);
	try {
		const auto offset = lseek(fd, 0, SEEK_END);
		if (offset < 0) {
			IoError("seek store");
		}
		WriteAll(fd, header);
		WriteAll(fd, record);
		WriteAll(fd, checksum);
		Sync(fd);
		Apply(record, static_cast<uint64_t>(offset) + HEADER_SIZE);
	} catch (...) {
		poisoned = true;
		throw;
	}
}
void Store::CheckManifestNode(const ManifestNode &node) const {
	if (node.depth > 15) {
		Fail("invalid manifest depth");
	}
	bool occupied = false;
	for (const auto &child : node.children) {
		if (!child) {
			continue;
		}
		occupied = true;
		if (!ValidHash(*child)) {
			Fail("invalid manifest child hash");
		}
		if (node.depth == 15) {
			if (chunks.count(*child) != 1) {
				Fail("manifest leaf references missing data chunk");
			}
		} else {
			const auto it = nodes.find(*child);
			if (it == nodes.end() || it->second.depth != node.depth + 1) {
				Fail("manifest child missing or wrong depth");
			}
		}
	}
	if (!occupied && node.depth != 0) {
		Fail("non-root manifest node cannot be empty");
	}
}
void Store::CheckCheckpointBlocks(const Hash &node, uint64_t prefix, uint64_t &next,
                                  uint64_t count, uint64_t block_size) const {
	const auto &entry = nodes.at(node);
	for (size_t i = 0; i < entry.children.size(); ++i) {
		if (!entry.children[i]) {
			continue;
		}
		const auto id = prefix | (static_cast<uint64_t>(i) << (4 * (15 - entry.depth)));
		if (entry.depth < 15) {
			CheckCheckpointBlocks(*entry.children[i], id, next, count, block_size);
		} else {
			if (id != next || id >= count || chunks.at(*entry.children[i]).length != block_size) {
				Fail("checkpoint block coverage or length mismatch");
			}
			++next;
		}
	}
}
void Store::CheckCheckpoint(const CheckpointDescriptor &checkpoint) const {
	const auto hdr = chunks.find(checkpoint.header);
	const auto root = nodes.find(checkpoint.manifest);
	if (hdr == chunks.end() || root == nodes.end() || root->second.depth != 0) {
		Fail("checkpoint header or manifest root missing");
	}
	auto expected = InspectCheckpointHeader(GetChunk(checkpoint.header), checkpoint.file_size);
	expected.header = checkpoint.header;
	expected.manifest = checkpoint.manifest;
	if (EncodeCheckpoint(expected) != EncodeCheckpoint(checkpoint)) {
		Fail("checkpoint descriptor disagrees with native header");
	}
	const auto count = (checkpoint.file_size - CHECKPOINT_HEADER_SIZE) / checkpoint.block_size;
	uint64_t next = 0;
	CheckCheckpointBlocks(checkpoint.manifest, 0, next, count, checkpoint.block_size);
	if (next != count) {
		Fail("checkpoint blocks missing");
	}
}
void Store::CheckCommit(const Commit &commit) const {
	const auto node = nodes.find(commit.root);
	const bool valid_root = chunks.count(commit.root) == 1 || checkpoints.count(commit.root) == 1 ||
	                        (node != nodes.end() && node->second.depth == 0);
	if (!ValidHash(commit.root) || !valid_root || commit.parents.size() > 8) {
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
void Store::Apply(const std::string &record, uint64_t payload_offset) {
	Reader reader(record);
	const auto kind = reader.Take(1);
	if (kind == "B") {
		const auto id = Id(record);
		auto result = chunks.emplace(id, ChunkLocation {payload_offset + 1, record.size() - 1});
		if (!result.second && GetChunk(id) != record.substr(1)) {
			Fail("chunk hash collision");
		}
	} else if (kind == "M") {
		auto node = DecodeNode(reader);
		CheckManifestNode(node);
		const auto id = Id(record);
		auto result = nodes.emplace(id, node);
		if (!result.second && EncodeNode(result.first->second) != record) {
			Fail("manifest node hash collision");
		}
	} else if (kind == "D") {
		auto checkpoint = DecodeCheckpoint(reader);
		CheckCheckpoint(checkpoint);
		const auto id = Id(record);
		auto result = checkpoints.emplace(id, checkpoint);
		if (!result.second && EncodeCheckpoint(result.first->second) != record) {
			Fail("checkpoint descriptor hash collision");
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
	CheckWritable();
	if (bytes.size() >= MAX_RECORD) {
		Fail("chunk too large");
	}
	const auto record = "B" + bytes;
	const auto id = Id(record);
	const auto it = chunks.find(id);
	if (it != chunks.end()) {
		if (GetChunk(id) != bytes) {
			Fail("chunk hash collision");
		}
	} else {
		Append(record);
	}
	return id;
}
std::string Store::GetChunk(const Hash &id) const {
	CheckHealthy();
	const auto &location = chunks.at(id);
	const auto data = ReadAt(fd, location.offset, location.length);
	if (Id("B" + data) != id) {
		Fail("data chunk checksum mismatch");
	}
	return data;
}
Hash Store::PutManifestNode(const ManifestNode &node) {
	CheckWritable();
	CheckManifestNode(node);
	const auto record = EncodeNode(node);
	const auto id = Id(record);
	const auto it = nodes.find(id);
	if (it != nodes.end()) {
		if (EncodeNode(it->second) != record) {
			Fail("manifest node hash collision");
		}
	} else {
		Append(record);
	}
	return id;
}
ManifestNode Store::GetManifestNode(const Hash &id) const {
	CheckHealthy();
	const auto it = nodes.find(id);
	if (it == nodes.end()) {
		Fail("unknown manifest node");
	}
	return it->second;
}
Hash Store::PutCheckpoint(const CheckpointDescriptor &checkpoint) {
	CheckWritable();
	CheckCheckpoint(checkpoint);
	const auto record = EncodeCheckpoint(checkpoint);
	const auto id = Id(record);
	const auto it = checkpoints.find(id);
	if (it != checkpoints.end()) {
		if (EncodeCheckpoint(it->second) != record) {
			Fail("checkpoint descriptor hash collision");
		}
	} else {
		Append(record);
	}
	return id;
}
CheckpointDescriptor Store::GetCheckpoint(const Hash &id) const {
	CheckHealthy();
	const auto it = checkpoints.find(id);
	if (it == checkpoints.end()) {
		Fail("unknown checkpoint descriptor");
	}
	return it->second;
}
Hash Store::PutCommit(const Commit &commit) {
	CheckWritable();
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
	CheckWritable();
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
size_t Store::ManifestNodeCount() const {
	CheckHealthy();
	return nodes.size();
}
} // namespace duckdb_vcs
