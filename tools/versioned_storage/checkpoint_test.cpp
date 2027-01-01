#include "checkpoint_archive.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
using namespace duckdb_vcs;
namespace {

void Require(bool value, const char *expression, int line) {
	if (!value) {
		throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
	}
}
#define CHECK(expr) Require(bool(expr), #expr, __LINE__)

template <class F>
void Reject(F action, const std::string &message) {
	try {
		action();
	} catch (const std::exception &error) {
		CHECK(std::string(error.what()).find(message) != std::string::npos);
		return;
	}
	throw std::runtime_error("expected rejection: " + message);
}

struct Temp {
	Temp() {
		char pattern[] = "/tmp/duckdb-vcs-m2-XXXXXX";
		auto dir = mkdtemp(pattern);
		if (!dir) {
			throw std::runtime_error("mkdtemp failed");
		}
		path = dir;
	}
	~Temp() {
		std::error_code error;
		fs::remove_all(path, error);
	}
	fs::path path;
};

constexpr uint64_t BLOCK = 16384;
void Number(std::string &bytes, size_t offset, uint64_t value) {
	for (unsigned i = 0; i < 8; ++i) {
		bytes.at(offset + i) = static_cast<char>((value >> (8 * i)) & 255);
	}
}
uint64_t ReadNumber(const std::string &bytes, size_t offset) {
	uint64_t result = 0;
	for (unsigned i = 0; i < 8; ++i) {
		result |= static_cast<uint64_t>(static_cast<unsigned char>(bytes.at(offset + i))) << (8 * i);
	}
	return result;
}
void Seal(std::string &header, size_t offset) {
	uint64_t sum = 5381;
	for (size_t at = offset + 8; at < offset + 4096; at += 8) {
		sum ^= ReadNumber(header, at) * UINT64_C(0xbf58476d1ce4e5b9);
	}
	Number(header, offset, sum);
}
// A structural native header fixture, not a queryable DuckDB database.
// Native SQL qualification is separately provided by native_checkpoint_test.py.
std::string Header(uint64_t count, uint64_t iteration) {
	std::string bytes(CHECKPOINT_HEADER_SIZE, '\0');
	bytes.replace(8, 4, "DUCK");
	Number(bytes, 12, 999);
	for (size_t offset : {4096, 8192}) {
		Number(bytes, offset + 8, offset == 4096 ? iteration : 0);
		Number(bytes, offset + 16, UINT64_MAX);
		Number(bytes, offset + 24, UINT64_MAX);
		Number(bytes, offset + 32, count);
		Number(bytes, offset + 40, BLOCK);
		Number(bytes, offset + 48, 2048);
		Number(bytes, offset + 56, 69);
		Seal(bytes, offset);
	}
	Seal(bytes, 0);
	return bytes;
}
std::string ReadFile(const fs::path &path) {
	std::ifstream stream(path, std::ios::binary);
	CHECK(stream.good());
	return std::string(std::istreambuf_iterator<char>(stream), {});
}
void WriteFile(const fs::path &path, const std::string &bytes) {
	std::ofstream stream(path, std::ios::binary | std::ios::trunc);
	stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	stream.close();
	CHECK(stream.good());
}

void Validate(const fs::path &path) {
	Store store(path.string());
	BlockManifest manifest(store);
	auto header = Header(2, 1);
	auto descriptor = InspectCheckpointHeader(header, CHECKPOINT_HEADER_SIZE + 2 * BLOCK);
	CHECK(descriptor.active_header == 1 && descriptor.iteration == 1);
	descriptor.header = store.PutChunk(header);
	descriptor.manifest = manifest.Write(manifest.Empty(), 0, std::string(BLOCK, 'A'));
	const auto partial = descriptor;
	Reject([&] { store.PutCheckpoint(partial); }, "blocks missing");
	descriptor.manifest = manifest.Write(descriptor.manifest, 1, std::string(BLOCK, 'B'));
	auto root = store.PutCheckpoint(descriptor);
	CHECK(store.PutCheckpoint(descriptor) == root);
	auto bad = descriptor;
	bad.iteration++;
	Reject([&] { store.PutCheckpoint(bad); }, "disagrees");
	bad = descriptor;
	bad.manifest = manifest.Write(descriptor.manifest, 2, std::string(BLOCK, 'C'));
	Reject([&] { store.PutCheckpoint(bad); }, "coverage");
	bad.manifest = manifest.Write(descriptor.manifest, 1, "wrong size");
	Reject([&] { store.PutCheckpoint(bad); }, "length mismatch");
	bad.manifest = manifest.Erase(descriptor.manifest, 0);
	Reject([&] { store.PutCheckpoint(bad); }, "coverage");
	bad.manifest = descriptor.header;
	Reject([&] { store.PutCheckpoint(bad); }, "root missing");
	header.at(100) ^= 1;
	Reject([&] { InspectCheckpointHeader(header, descriptor.file_size); }, "checksum");
	header = Header(2, 1);
	Number(header, 20, 1);
	Seal(header, 0);
	Reject([&] { InspectCheckpointHeader(header, descriptor.file_size); }, "encrypted");
	header = Header(2, 1);
	Number(header, 12, 64);
	Seal(header, 0);
	Reject([&] { InspectCheckpointHeader(header, descriptor.file_size); }, "version");
	std::cout << "PASS: typed descriptor geometry, complete coverage, native header checksum and invalid roots\n";
}

void Recovery(const fs::path &path, const fs::path &candidate) {
	std::string prefix, complete;
	Hash base, next;
	CheckpointDescriptor descriptor;
	{
		Store store(path.string());
		BlockManifest manifest(store);
		auto header = Header(1, 1);
		auto first = InspectCheckpointHeader(header, CHECKPOINT_HEADER_SIZE + BLOCK);
		first.header = store.PutChunk(header);
		first.manifest = manifest.Write(manifest.Empty(), 0, std::string(BLOCK, 'A'));
		base = store.PutCommit({store.PutCheckpoint(first), {}, 1, "", ""});
		store.Advance("main", std::nullopt, base);
		header = Header(1, 2);
		descriptor = InspectCheckpointHeader(header, CHECKPOINT_HEADER_SIZE + BLOCK);
		descriptor.header = store.PutChunk(header);
		descriptor.manifest = manifest.Write(first.manifest, 0, std::string(BLOCK, 'B'));
		prefix = ReadFile(path);
		next = store.PutCommit({store.PutCheckpoint(descriptor), {base}, 2, "", ""});
		store.Advance("main", base, next);
		complete = ReadFile(path);
	}
	for (size_t i = prefix.size(); i < complete.size(); ++i) {
		WriteFile(candidate, complete.substr(0, i));
		Store store(candidate.string());
		CheckpointArchive archive(store);
		CHECK(store.Head("main") == base);
		CHECK(archive.Read(store.GetCommit(base).root, CHECKPOINT_HEADER_SIZE, 1) == "A");
		CHECK(store.PutCommit({store.PutCheckpoint(descriptor), {base}, 2, "", ""}) == next);
		store.Advance("main", base, next);
		CHECK(ReadFile(candidate) == complete);
	}
	std::cout << "PASS: " << complete.size() - prefix.size()
	          << " interrupted descriptor/commit/ref prefixes recover to exact file\n";
}

void Shrink(const fs::path &path, const fs::path &source, const fs::path &output) {
	Store store(path.string());
	CheckpointArchive archive(store);
	const auto before = Header(2, 1) + std::string(BLOCK, 'A') + std::string(BLOCK, 'B');
	WriteFile(source, before);
	auto a = archive.Capture(source.string());
	const auto after = Header(1, 2) + std::string(BLOCK, 'A');
	WriteFile(source, after);
	auto b = archive.Capture(source.string(), a);
	BlockManifest manifest(store);
	auto diff = manifest.Diff(store.GetCheckpoint(a).manifest, store.GetCheckpoint(b).manifest);
	CHECK(diff.changes.size() == 1 && diff.changes[0].id == 1 && !diff.changes[0].after);
	CHECK(archive.Read(a, 0, before.size()) == before);
	CHECK(archive.Read(b, 0, after.size()) == after);
	archive.Restore(b, output.string());
	CHECK(ReadFile(output) == after);
	Reject([&] { archive.Restore(a, output.string()); }, "destination must not exist");
	CHECK(ReadFile(output) == after);
	std::cout << "PASS: shrinking capture removes only trailing block references; old revision retained\n";
}

void RejectWalSidecars(const fs::path &path, const fs::path &source) {
	Store store(path.string());
	CheckpointArchive archive(store);
	WriteFile(source, Header(1, 1) + std::string(BLOCK, 'A'));
	for (const auto &suffix : {".wal", ".checkpoint.wal", ".wal.checkpoint", ".wal.recovery"}) {
		const auto sidecar = source.string() + suffix;
		WriteFile(sidecar, "unreplayed WAL");
		Reject([&] { archive.Capture(source.string()); }, "WAL sidecar");
		fs::remove(sidecar);
	}
	CHECK(store.ChunkCount() == 0);
}

} // namespace

int main() {
	try {
		Temp temp;
		RejectWalSidecars(temp.path / "wal-store", temp.path / "wal-source");
		Validate(temp.path / "validation");
		Recovery(temp.path / "recovery", temp.path / "candidate");
		Shrink(temp.path / "shrink", temp.path / "source", temp.path / "output");
		std::cout << "All M2 checkpoint archive tests passed\n";
		return 0;
	} catch (const std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
