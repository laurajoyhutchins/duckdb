#include "checkpoint_overlay.hpp"
#include "checkpoint_archive.hpp"
#include <algorithm>
#include <cstdlib>
#include <csignal>
#include <sys/resource.h>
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

void Overlay(const fs::path &path, const fs::path &source, const fs::path &candidate) {
	const auto base_bytes = Header(3, 1) + std::string(BLOCK, 'A') + std::string(BLOCK, 'B') + std::string(BLOCK, 'C');
	WriteFile(source, base_bytes);
	Hash base, published;
	std::string before_publish, complete, oracle;
	{
		Store store(path.string());
		CheckpointArchive archive(store);
		const auto root = archive.Capture(source.string());
		base = store.PutCommit({root, {}, 1, "", "base"});
		store.Advance("main", std::nullopt, base);
		CheckpointOverlay overlay(store, base);
		CHECK(overlay.Size() == base_bytes.size());
		CHECK(overlay.Read(0, base_bytes.size()) == base_bytes);
		CHECK(overlay.Seal() == root);
		oracle = base_bytes;
		auto write = [&](uint64_t at, const std::string &data) {
			overlay.Write(at, data);
			if (!data.empty()) {
				if (at + data.size() > oracle.size()) oracle.resize(at + data.size(), '\0');
				oracle.replace(at, data.size(), data);
			}
			CHECK(overlay.Size() == oracle.size());
			CHECK(overlay.Read(0, oracle.size()) == oracle);
		};
		auto truncate = [&](uint64_t size) {
			overlay.Truncate(size);
			oracle.resize(size, '\0');
			CHECK(overlay.Read(0, oracle.size()) == oracle);
		};
		write(CHECKPOINT_HEADER_SIZE - 3, "header/block");
		write(CHECKPOINT_HEADER_SIZE + 2 * BLOCK - 2, "cross-block");
		truncate(CHECKPOINT_HEADER_SIZE + 2 * BLOCK + 7);
		truncate(CHECKPOINT_HEADER_SIZE + 4 * BLOCK);
		CHECK(overlay.Read(CHECKPOINT_HEADER_SIZE + 2 * BLOCK + 7, BLOCK) == std::string(BLOCK, '\0'));
		write(CHECKPOINT_HEADER_SIZE + 4 * BLOCK + 20, "sparse-tail");
		write(overlay.Size() + 123, "");
		write(0, Header(5, 2));
		Reject([&] { overlay.Seal(); }, "geometry");
		truncate(CHECKPOINT_HEADER_SIZE + 5 * BLOCK);
		write(0, Header(5, 2));
		Reject([&] { overlay.Read(overlay.Size() - 1, 2); }, "bounds");
		Reject([&] { overlay.Truncate(CHECKPOINT_HEADER_SIZE - 1); }, "header");
		Reject([&] { overlay.Write(UINT64_MAX, "overflow"); }, "range");
		CHECK(overlay.Read(0, oracle.size()) == oracle);
		CHECK(store.Head("main") == base);
		CHECK(archive.Read(root, 0, base_bytes.size()) == base_bytes);
		Reject([&] { overlay.Publish("main", std::nullopt, 2, "", "stale"); }, "stale");
		before_publish = ReadFile(path);
		published = overlay.Publish("main", base, 2, "", "updated");
		CHECK(store.Head("main") == published);
		CHECK(store.GetCommit(published).parents == std::vector<Hash>{base});
		const auto checkpoint = store.GetCommit(published).root;
		CHECK(archive.Read(checkpoint, 0, oracle.size()) == oracle);
		CHECK(archive.Read(root, 0, base_bytes.size()) == base_bytes);
		complete = ReadFile(path);
		// The exact same sealed snapshot can be published to a new branch from the same base.
		auto branch = overlay.Publish("feature", std::nullopt, 3, "", "branch");
		CHECK(store.GetCommit(branch).root == checkpoint && store.Head("feature") == branch);
		Reject([&] { overlay.Publish("main", published, 3, "", "wrong parent"); }, "base");
	}
	// Sample publication truncations; both permissible heads must have exact images.
	const auto suffix = complete.size() - before_publish.size();
	for (size_t i = 0; i <= suffix; i += std::max<size_t>(1, suffix / 40)) {
		WriteFile(candidate, complete.substr(0, before_publish.size() + i));
		Store reader(candidate.string());
		CheckpointArchive archive(reader);
		const auto head = reader.Head("main").value();
		CHECK(head == (i < suffix ? base : published));
		const auto &expected = head == base ? base_bytes : oracle;
		CHECK(archive.Read(reader.GetCommit(head).root, 0, expected.size()) == expected);
	}
	WriteFile(candidate, complete);
	{ Store reader(candidate.string()); CHECK(reader.Head("main") == published); }
	std::cout << "PASS: COW byte ranges, zero-fill, truncation, immutable parent, branch CAS and interrupted publication\n";
}


void DedupAndAbandon(const fs::path &path, const fs::path &source) {
	const auto bytes = Header(4, 1) + std::string(BLOCK, 'A') + std::string(BLOCK, 'B') +
	                   std::string(BLOCK, 'C') + std::string(BLOCK, 'D');
	WriteFile(source, bytes);
	Hash parent;
	{
		Store store(path.string());
		CheckpointArchive archive(store);
		const auto descriptor = archive.Capture(source.string());
		parent = store.PutCommit({descriptor, {}, 1, "", "parent"});
		store.Advance("main", std::nullopt, parent);
		const auto before = store.ChunkCount();
		{
			CheckpointOverlay abandoned(store, parent);
			abandoned.Write(CHECKPOINT_HEADER_SIZE + 3, "discarded");
		}
		CHECK(store.Head("main") == parent);
		CHECK(archive.Read(descriptor, 0, bytes.size()) == bytes);
		CHECK(store.ChunkCount() == before);
		CheckpointOverlay overlay(store, parent);
		overlay.Write(CHECKPOINT_HEADER_SIZE + BLOCK + 4, "changed");
		for (int i = 0; i < 40; ++i) overlay.Write(CHECKPOINT_HEADER_SIZE + BLOCK + 12, std::to_string(i));
		overlay.Write(0, Header(4, 2));
		CHECK(store.ChunkCount() == before);
		const auto size_before_seal = fs::file_size(path);
		auto sealed = overlay.Seal();
		CHECK(fs::file_size(path) - size_before_seal < 2 * BLOCK + 64 * 1024);
		BlockManifest manifest(store);
		const auto old_root = store.GetCheckpoint(descriptor).manifest;
		const auto new_root = store.GetCheckpoint(sealed).manifest;
		const auto diff = manifest.Diff(old_root, new_root);
		CHECK(diff.changes.size() == 1 && diff.changes[0].id == 1);
		CHECK(store.ChunkCount() == before + 2);
		CHECK(store.Head("main") == parent);
	}
	{
		Store reader(path.string(), StoreAccess::READ_ONLY);
		Reject([&] { CheckpointOverlay overlay(reader, parent); }, "read-only");
	}
	std::cout << "PASS: abandoned writes invisible, single dirty block, read-only opener rejection\n";
}


void SpoolFailure(const fs::path &path, const fs::path &source) {
	WriteFile(source, Header(1, 1) + std::string(BLOCK, 'A'));
	Store store(path.string());
	CheckpointArchive archive(store);
	const auto root = archive.Capture(source.string());
	const auto base = store.PutCommit({root, {}, 1, "", "base"});
	store.Advance("main", std::nullopt, base);
	const auto before = ReadFile(path);
	CheckpointOverlay overlay(store, base);
	// Linux EFBIG after a partial scratch write. Restore process settings
	// even when an assertion throws; the archive must remain unchanged.
	struct LimitGuard {
		struct rlimit previous {};
		using Handler = void (*)(int);
		Handler signal_handler;
		LimitGuard() {
			CHECK(getrlimit(RLIMIT_FSIZE, &previous) == 0);
			signal_handler = std::signal(SIGXFSZ, SIG_IGN);
			CHECK(signal_handler != SIG_ERR);
			struct rlimit limited = previous;
			limited.rlim_cur = BLOCK / 2;
			if (setrlimit(RLIMIT_FSIZE, &limited) != 0) {
				std::signal(SIGXFSZ, signal_handler);
				throw std::runtime_error("setrlimit failed");
			}
		}
		~LimitGuard() {
			setrlimit(RLIMIT_FSIZE, &previous);
			std::signal(SIGXFSZ, signal_handler);
		}
	};
	{
		LimitGuard limit;
		Reject([&] { overlay.Write(CHECKPOINT_HEADER_SIZE, "changed"); }, "overlay spool");
	}
	Reject([&] { overlay.Read(0, 1); }, "discard");
	Reject([&] { overlay.Publish("main", base, 2, "", "failed"); }, "discard");
	CHECK(store.Head("main") == base && ReadFile(path) == before);
	std::cout << "PASS: partial scratch IO failure poisons overlay without modifying archive\n";
}

void Randomized(const fs::path &path, const fs::path &source) {
	auto oracle = Header(3, 1) + std::string(3 * BLOCK, 'z');
	WriteFile(source, oracle);
	Store store(path.string());
	CheckpointArchive archive(store);
	const auto root = archive.Capture(source.string());
	const auto base = store.PutCommit({root, {}, 1, "", "base"});
	CheckpointOverlay overlay(store, base);
	uint64_t seed = 0xabcdef;
	auto random = [&] { seed = seed * 6364136223846793005ULL + 1; return seed >> 32; };
	for (size_t i = 0; i < 160; ++i) {
		if (random() % 3 == 0) {
			const auto size = CHECKPOINT_HEADER_SIZE + random() % (5 * BLOCK);
			overlay.Truncate(size);
			oracle.resize(size, '\0');
		} else {
			const auto at = random() % (CHECKPOINT_HEADER_SIZE + 5 * BLOCK);
			const auto bytes = std::string(random() % 200 + 1, static_cast<char>(random() & 255));
			overlay.Write(at, bytes);
			if (at + bytes.size() > oracle.size()) oracle.resize(at + bytes.size(), '\0');
			oracle.replace(at, bytes.size(), bytes);
		}
		CHECK(overlay.Size() == oracle.size());
		CHECK(overlay.Read(0, oracle.size()) == oracle);
	}
	std::cout << "PASS: 160 randomized operations against an independent byte-vector oracle\n";
}

// External real-DuckDB fixture: apply changed 4 KiB ranges to the old image,
// compare the resulting checkpoint ID with independent whole-file capture.
void Replay(const fs::path &before, const fs::path &after, const fs::path &path, const fs::path &output) {
	const auto old_bytes = ReadFile(before), target = ReadFile(after);
	Store store(path.string());
	CheckpointArchive archive(store);
	const auto original = archive.Capture(before.string());
	const auto base = store.PutCommit({original, {}, 1, "", "base"});
	store.Advance("main", std::nullopt, base);
	CheckpointOverlay overlay(store, base);
	overlay.Truncate(target.size());
	for (size_t at = 0; at < target.size(); at += 4096) {
		const auto bytes = target.substr(at, 4096);
		if (overlay.Read(at, bytes.size()) != bytes) overlay.Write(at, bytes);
	}
	const auto commit = overlay.Publish("main", base, 2, "", "native byte replay");
	const auto checkpoint = store.GetCommit(commit).root;
	CHECK(checkpoint == archive.Capture(after.string(), original));
	archive.Restore(checkpoint, output.string());
	CHECK(ReadFile(output) == target);
	CHECK(archive.Read(original, 0, old_bytes.size()) == old_bytes);
	std::cout << "PASS: exact descriptor and file agreement with independent native checkpoint capture\n";
}
} // namespace

int main(int argc, char **argv) {
	try {
		if (argc == 5) { Replay(argv[1], argv[2], argv[3], argv[4]); return 0; }
		CHECK(argc == 1);
		Temp temp;
		Overlay(temp.path / "archive", temp.path / "source", temp.path / "candidate");
		Randomized(temp.path / "random", temp.path / "random-source");
		DedupAndAbandon(temp.path / "dedup", temp.path / "dedup-source");
		SpoolFailure(temp.path / "failure", temp.path / "failure-source");
		return 0;
	} catch (const std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
