#include "block_manifest.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <stdexcept>

#include <openssl/evp.h>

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
	} catch (const std::exception &e) {
		CHECK(std::string(e.what()).find(message) != std::string::npos);
		return;
	}
	throw std::runtime_error("expected rejection: " + message);
}

struct Temp {
	Temp() {
		char pattern[] = "/tmp/duckdb-vcs-m1-XXXXXX";
		const auto dir = mkdtemp(pattern);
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

std::string ReadFile(const fs::path &path) {
	std::ifstream stream(path, std::ios::binary);
	CHECK(stream.good());
	return std::string(std::istreambuf_iterator<char>(stream), {});
}

void WriteFile(const fs::path &path, const std::string &data) {
	std::ofstream stream(path, std::ios::binary | std::ios::trunc);
	stream.write(data.data(), static_cast<std::streamsize>(data.size()));
	stream.close();
	CHECK(stream.good());
}

void Sharing(const fs::path &path) {
	constexpr auto upper = std::numeric_limits<BlockId>::max();
	Hash original, revised, base, next, empty;
	{
		Store store(path.string());
		BlockManifest manifest(store);
		empty = manifest.Empty();
		CHECK(manifest.Empty() == empty);
		CHECK(!manifest.Read(empty, 0));
		original = empty;
		for (BlockId id = 0; id < 256; ++id) {
			original = manifest.Write(original, id, std::string(4096, static_cast<char>(id)));
		}
		original = manifest.Write(original, upper, "");
		base = store.PutCommit({original, {}, 1, "author", "base"});
		store.Advance("main", std::nullopt, base);
		const auto nodes_before = store.ManifestNodeCount();
		const auto chunks_before = store.ChunkCount();
		const auto file_before = fs::file_size(path);
		revised = manifest.Write(original, 77, std::string(4095, 'x') + "y");
		CHECK(store.ManifestNodeCount() - nodes_before == 16);
		CHECK(store.ChunkCount() - chunks_before == 1);
		const auto bytes_added = fs::file_size(path) - file_before;
		CHECK(bytes_added < 256 * 4096);
		CHECK(store.GetManifestNode(original).children[15] == store.GetManifestNode(revised).children[15]);
		auto diff = manifest.Diff(original, revised);
		CHECK(diff.visited == 16);
		CHECK(diff.changes.size() == 1 && diff.changes[0].id == 77);
		CHECK(diff.changes[0].before == manifest.Lookup(original, 77));
		CHECK(diff.changes[0].after == manifest.Lookup(revised, 77));
		const auto unchanged_size = fs::file_size(path);
		CHECK(manifest.Write(revised, 77, std::string(4095, 'x') + "y") == revised);
		CHECK(manifest.Erase(revised, 256) == revised);
		CHECK(manifest.Diff(revised, revised).visited == 0);
		CHECK(fs::file_size(path) == unchanged_size);
		next = store.PutCommit({revised, {base}, 2, "author", "replace"});
		store.Advance("main", base, next);
		store.Advance("history", std::nullopt, base);
		auto removed = manifest.Erase(revised, upper);
		CHECK(!manifest.Read(removed, upper));
		CHECK(manifest.Read(revised, upper) == std::string());
		CHECK(manifest.Set(removed, upper, *manifest.Lookup(revised, upper)) == revised);
		CHECK(manifest.Erase(manifest.Write(empty, upper, "one"), upper) == empty);
		CHECK(manifest.Diff(empty, original).changes.size() == 257);
		std::cout << "PASS: 257 sparse blocks; one update writes 16 nodes and 1 payload, "
		          << bytes_added << " bytes appended; 16 diff nodes visited\n";
	}
	{
		Store store(path.string());
		BlockManifest manifest(store);
		CHECK(store.Head("history") == base && store.Head("main") == next);
		CHECK(store.GetCommit(base).root == original && store.GetCommit(next).root == revised);
		for (BlockId id = 0; id < 256; ++id) {
			auto old = std::string(4096, static_cast<char>(id));
			CHECK(manifest.Read(original, id) == old);
			CHECK(manifest.Read(revised, id) == (id == 77 ? std::string(4095, 'x') + "y" : old));
		}
		CHECK(manifest.Read(original, upper) == std::string());
		CHECK(manifest.Read(revised, upper) == std::string());
		CHECK(!manifest.Read(revised, 256));
		CHECK(manifest.Diff(original, revised).changes.size() == 1);
	}
	std::cout << "PASS: historical and current revisions fully verified after reopening\n";
}

using Model = std::map<BlockId, std::string>;
struct Version {
	Hash root;
	Model model;
};
void Compare(BlockManifest &manifest, const Version &before, const Version &after) {
	auto delta = manifest.Diff(before.root, after.root);
	Model expected = before.model;
	std::optional<BlockId> previous;
	for (const auto &change : delta.changes) {
		CHECK(!previous || *previous < change.id);
		previous = change.id;
		CHECK(change.before != change.after);
		CHECK(change.before == manifest.Lookup(before.root, change.id));
		CHECK(change.after == manifest.Lookup(after.root, change.id));
		if (change.after) {
			CHECK(manifest.Read(after.root, change.id).has_value());
			expected[change.id] = *manifest.Read(after.root, change.id);
		} else {
			CHECK(expected.erase(change.id) == 1);
		}
	}
	CHECK(expected == after.model);
	for (const auto &entry : after.model) {
		CHECK(manifest.Read(after.root, entry.first) == entry.second);
	}
	// Compare from the empty map too, so missing as well as extra blocks are detected.
	auto all = manifest.Diff(manifest.Empty(), after.root);
	CHECK(all.changes.size() == after.model.size());
	for (const auto &entry : all.changes) {
		CHECK(after.model.count(entry.id) == 1);
	}
}
void Oracle(const fs::path &path) {
	std::vector<Version> versions;
	std::mt19937_64 rng(0xD00CDB);
	{
		Store store(path.string());
		BlockManifest manifest(store);
		versions.push_back({manifest.Empty(), {}});
		for (size_t step = 0; step < 200; ++step) {
			const auto &prior = versions[(step % 5 == 0) ? rng() % versions.size() : versions.size() - 1];
			auto next = prior;
			const BlockId id = step % 7 == 0 ? rng() : rng() % 31;
			switch (rng() % 3) {
			case 0:
				next.root = manifest.Erase(next.root, id);
				next.model.erase(id);
				break;
			default: {
				auto data = std::string(static_cast<size_t>(rng() % 32), static_cast<char>(rng() % 8));
				next.root = manifest.Write(next.root, id, data);
				next.model[id] = data;
				break;
			}
			}
			CHECK(manifest.Read(next.root, id) ==
			      (next.model.count(id) ? std::optional<std::string>(next.model.at(id)) : std::nullopt));
			Compare(manifest, prior, next);
			Compare(manifest, versions[rng() % versions.size()], next);
			versions.push_back(std::move(next));
		}
		// Reverse insertion order reconstructs exactly the same root.
		auto reverse = manifest.Empty();
		const auto &last = versions.back();
		for (auto it = last.model.rbegin(); it != last.model.rend(); ++it) {
			reverse = manifest.Write(reverse, it->first, it->second);
		}
		CHECK(reverse == last.root);
	}
	{
		Store store(path.string());
		BlockManifest manifest(store);
		for (const auto &version : versions) {
			Compare(manifest, versions.front(), version);
		}
	}
	std::cout << "PASS: 200 deterministic branched edits against std::map oracle; all 201 roots reopened\n";
}

void Validation(const fs::path &path) {
	Store store(path.string());
	BlockManifest manifest(store);
	auto empty = manifest.Empty();
	auto chunk = store.PutChunk("bytes");
	auto size = fs::file_size(path);
	ManifestNode node;
	node.depth = 16;
	Reject([&] { store.PutManifestNode(node); }, "invalid manifest depth");
	node.depth = 2;
	Reject([&] { store.PutManifestNode(node); }, "cannot be empty");
	node.depth = 0;
	node.children[0] = chunk;
	Reject([&] { store.PutManifestNode(node); }, "wrong depth");
	node.children[0] = empty;
	Reject([&] { store.PutManifestNode(node); }, "wrong depth");
	node.depth = 15;
	Reject([&] { store.PutManifestNode(node); }, "missing data chunk");
	node.children[0] = std::string(64, '0');
	Reject([&] { store.PutManifestNode(node); }, "missing data chunk");
	node.children[0] = "invalid";
	Reject([&] { store.PutManifestNode(node); }, "invalid manifest child hash");
	Reject([&] { manifest.Set(empty, 0, std::string(64, '0')); }, "missing data chunk");
	Reject([&] { manifest.Write(chunk, 0, "new bytes"); }, "unknown manifest node");
	CHECK(fs::file_size(path) == size);
	node.children[0] = chunk;
	auto interior = store.PutManifestNode(node);
	size = fs::file_size(path);
	Reject([&] { manifest.Lookup(interior, 0); }, "depth zero");
	Reject([&] { store.PutCommit({interior, {}, 1, "", ""}); }, "invalid commit root");
	CHECK(fs::file_size(path) == size);
	// A legacy opaque root remains valid but never masquerades as a typed manifest.
	auto legacy = store.PutCommit({chunk, {}, 1, "", "legacy"});
	CHECK(store.GetCommit(legacy).root == chunk);
	Reject([&] { manifest.Lookup(chunk, 0); }, "unknown manifest node");
	std::cout << "PASS: invalid depth, leaf, missing edge and opaque root rejected without writes\n";
}

// Generate checksummed records separately from the store writer. A checksum
// is not permission to bypass structural integrity verification at replay.
std::string Digest(const std::string &bytes) {
	unsigned char out[32];
	unsigned int size = 0;
	CHECK(EVP_Digest(bytes.data(), bytes.size(), out, &size, EVP_sha256(), nullptr) == 1);
	CHECK(size == sizeof(out));
	return std::string(reinterpret_cast<char *>(out), size);
}
std::string Frame(const std::string &payload) {
	std::string prefix = "OBJ1";
	auto length = static_cast<uint64_t>(payload.size());
	for (unsigned i = 0; i < 8; ++i) {
		prefix += static_cast<char>((length >> (8 * i)) & 255);
	}
	return prefix + Digest(prefix) + payload + Digest(payload);
}
std::string Hex(const std::string &bytes) {
	const char *hex = "0123456789abcdef";
	std::string result;
	for (unsigned char byte : bytes) {
		result += hex[byte >> 4];
		result += hex[byte & 15];
	}
	return result;
}
void Number(std::string &bytes, uint64_t value) {
	for (unsigned i = 0; i < 8; ++i) {
		bytes += static_cast<char>((value >> (8 * i)) & 255);
	}
}
void Field(std::string &bytes, const std::string &value) {
	Number(bytes, value.size());
	bytes += value;
}
void Legacy(const fs::path &path) {
	// Independent M0 fixture encoder; no M1 store calls used to create it.
	const std::string payload = "Blegacy bytes";
	const auto chunk = Hex(Digest(payload));
	std::string commit = "C";
	Field(commit, chunk);
	Number(commit, 0);
	Number(commit, 19);
	Field(commit, "author");
	Field(commit, "legacy");
	const auto id = Hex(Digest(commit));
	std::string ref = "R";
	Field(ref, "main");
	Field(ref, "");
	Field(ref, id);
	const auto fixture = "DVCSM0\r\n" + Frame(payload) + Frame(commit) + Frame(ref);
	WriteFile(path, fixture);
	{
		Store store(path.string());
		CHECK(store.Head("main") == id);
		CHECK(store.GetChunk(chunk) == "legacy bytes");
		CHECK(store.GetCommit(id).root == chunk);
		CHECK(store.PutCommit({chunk, {}, 19, "author", "legacy"}) == id);
		CHECK(ReadFile(path) == fixture);
		BlockManifest manifest(store);
		auto root = manifest.Set(manifest.Empty(), 9, chunk);
		auto next = store.PutCommit({root, {id}, 20, "", "M1"});
		store.Advance("main", id, next);
	}
	{
		Store store(path.string());
		BlockManifest manifest(store);
		CHECK(manifest.Read(store.GetCommit(*store.Head("main")).root, 9) == "legacy bytes");
		CHECK(store.GetCommit(id).root == chunk);
	}
	std::cout << "PASS: independent M0-format fixture opens unchanged and extends to M1\n";
}
void DiskReadIntegrity(const fs::path &path) {
	{
		Store store(path.string());
		auto id = store.PutChunk("disk backed");
		CHECK(store.GetChunk(id) == "disk backed");
		// Simulate media corruption after open without changing file length.
		// External modification of an open store is not a supported operation.
		std::fstream io(path, std::ios::binary | std::ios::in | std::ios::out);
		CHECK(io.good());
		io.seekp(8 + 44 + 1);
		io.put('X');
		io.close();
		CHECK(io.good());
		Reject([&] { store.GetChunk(id); }, "data chunk checksum mismatch");
	}
	Reject([&] { Store store(path.string()); }, "frame checksum mismatch");
	std::cout << "PASS: on-demand reads detect payload corruption after open\n";
}
void Corruption(const fs::path &path, const fs::path &candidate) {
	std::string prefix;
	Hash root, chunk;
	{
		Store store(path.string());
		BlockManifest manifest(store);
		root = manifest.Empty();
		chunk = store.PutChunk("data");
		prefix = ReadFile(path);
	}
	const std::vector<std::pair<std::string, std::string>> cases = {
	    {std::string("M\x10\0\0", 4), "invalid manifest depth"},
	    {std::string("M\x01\0\0", 4), "cannot be empty"},
	    {std::string("M\x00\x01\0", 4) + root, "wrong depth"},
	    {std::string("M\x0f\x01\0", 4) + root, "missing data chunk"},
	    {std::string("M\x0f\x01\0", 4) + std::string(64, '0'), "missing data chunk"},
	    {std::string("M\x0f\x01\0", 4) + chunk.substr(1), "truncated object encoding"},
	    {std::string("M\x0f\x01\0", 4) + chunk + "extra", "trailing object bytes"}};
	for (const auto &entry : cases) {
		auto data = prefix + Frame(entry.first);
		WriteFile(candidate, data);
		Reject([&] { Store store(candidate.string()); }, entry.second);
		CHECK(ReadFile(candidate) == data);
	}
	std::cout << "PASS: " << cases.size() << " checksummed but structurally invalid manifest frames rejected\n";
}

void Recovery(const fs::path &path, const fs::path &candidate) {
	Hash base, next, old_root, new_root;
	std::string prefix, complete;
	{
		Store store(path.string());
		BlockManifest manifest(store);
		old_root = manifest.Write(manifest.Empty(), 42, "prior");
		base = store.PutCommit({old_root, {}, 1, "", ""});
		store.Advance("main", std::nullopt, base);
		prefix = ReadFile(path);
		new_root = manifest.Write(old_root, 42, "next");
		next = store.PutCommit({new_root, {base}, 2, "", ""});
		store.Advance("main", base, next);
		complete = ReadFile(path);
	}
	for (size_t i = prefix.size(); i < complete.size(); ++i) {
		WriteFile(candidate, complete.substr(0, i));
		Store recovered(candidate.string());
		BlockManifest manifest(recovered);
		CHECK(recovered.Head("main") == base);
		CHECK(manifest.Read(recovered.GetCommit(base).root, 42) == "prior");
		// Resume publication. Existing complete chunks/nodes are deduplicated.
		CHECK(manifest.Write(old_root, 42, "next") == new_root);
		CHECK(recovered.PutCommit({new_root, {base}, 2, "", ""}) == next);
		recovered.Advance("main", base, next);
		CHECK(ReadFile(candidate) == complete);
	}
	WriteFile(candidate, complete);
	{
		Store recovered(candidate.string());
		BlockManifest manifest(recovered);
		CHECK(recovered.Head("main") == next);
		CHECK(manifest.Read(recovered.GetCommit(next).root, 42) == "next");
		CHECK(manifest.Read(old_root, 42) == "prior");
	}
	std::cout << "PASS: " << complete.size() - prefix.size()
	          << " incomplete revision-publication prefixes; retry reproduces exact file\n";
}
} // namespace

int main() {
	try {
		Temp temp;
		Sharing(temp.path / "sharing");
		Oracle(temp.path / "oracle");
		Validation(temp.path / "validation");
		Corruption(temp.path / "corrupt", temp.path / "candidate");
		Legacy(temp.path / "legacy");
		DiskReadIntegrity(temp.path / "disk");
		Recovery(temp.path / "recovery", temp.path / "candidate");
		std::cout << "All M1 tests passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
