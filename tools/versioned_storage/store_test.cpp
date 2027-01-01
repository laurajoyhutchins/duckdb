#include "store.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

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
		char pattern[] = "/tmp/duckdb-vcs-m0-XXXXXX";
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
std::string Read(const fs::path &path) {
	std::ifstream stream(path, std::ios::binary);
	CHECK(stream.good());
	return std::string(std::istreambuf_iterator<char>(stream), {});
}
void Write(const fs::path &path, const std::string &data) {
	std::ofstream stream(path, std::ios::binary | std::ios::trunc);
	stream.write(data.data(), static_cast<std::streamsize>(data.size()));
	stream.close();
	CHECK(stream.good());
}
void Graph(const fs::path &path) {
	Hash root, base, left, right, merge, empty;
	{
		Store store(path.string());
		CHECK(!store.Head("main"));
		root = store.PutChunk(std::string("abc\0xyz", 7));
		empty = store.PutChunk("");
		const auto initial_size = fs::file_size(path);
		CHECK(root == store.PutChunk(std::string("abc\0xyz", 7)));
		CHECK(fs::file_size(path) == initial_size);
		CHECK(store.ChunkCount() == 2);
		base = store.PutCommit({root, {}, 1, "Laura", "base"});
		CHECK(base != root);
		const auto commit_size = fs::file_size(path);
		CHECK(base == store.PutCommit({root, {}, 1, "Laura", "base"}));
		CHECK(fs::file_size(path) == commit_size);
		store.Advance("main", std::nullopt, base);
		store.Advance("feature", std::nullopt, base);
		left = store.PutCommit({store.PutChunk("left"), {base}, 2, "Laura", "left"});
		right = store.PutCommit({store.PutChunk("right"), {base}, 2, "Laura", "right"});
		store.Advance("main", base, left);
		store.Advance("feature", base, right);
		merge = store.PutCommit({store.PutChunk("merged"), {left, right}, 3, "Laura", "merge"});
		store.Advance("main", left, merge);
		CHECK(store.Head("main") == merge);
		CHECK(store.Head("feature") == right);
		const auto before = fs::file_size(path);
		Reject([&] { store.Advance("main", base, right); }, "stale");
		Reject([&] { store.Advance("main", std::nullopt, right); }, "stale");
		Reject([&] { store.Advance("missing", left, right); }, "stale");
		Reject([&] { store.Advance("main", merge, root); }, "invalid branch");
		Reject([&] { store.Advance("bad branch", std::nullopt, right); }, "invalid branch");
		Reject([&] { store.PutCommit({base, {}, 1, "", ""}); }, "invalid commit root");
		Reject([&] { store.PutCommit({root, {root}, 1, "", ""}); }, "missing");
		Reject([&] { store.PutCommit({root, {base, base}, 1, "", ""}); }, "duplicate");
		CHECK(fs::file_size(path) == before);
		Reject([&] { Store concurrent(path.string()); }, "lock store");
	}
	{
		Store store(path.string());
		CHECK(store.Head("main") == merge);
		CHECK(store.Head("feature") == right);
		CHECK(store.GetCommit(merge).parents == (std::vector<Hash>{left, right}));
		CHECK(store.GetCommit(left).parents == (std::vector<Hash>{base}));
		CHECK(store.GetCommit(right).parents == (std::vector<Hash>{base}));
		CHECK(store.GetChunk(root) == std::string("abc\0xyz", 7));
		CHECK(store.GetChunk(empty).empty());
		CHECK(store.ChunkCount() == 5);
		CHECK(store.CommitCount() == 4);
		CHECK(store.PutCommit({root, {}, 1, "Laura", "base"}) == base);
	}
	std::cout << "PASS: graph, deduplication, CAS, validation, reopen and exclusive lock\n";
}
void Recovery(const fs::path &path, const fs::path &candidate) {
	Hash base, next;
	std::string prefix, complete;
	{
		Store store(path.string());
		base = store.PutCommit({store.PutChunk("A"), {}, 1, "", ""});
		store.Advance("main", std::nullopt, base);
		next = store.PutCommit({store.PutChunk("B"), {base}, 2, "", ""});
		prefix = Read(path);
		store.Advance("main", base, next);
		complete = Read(path);
	}
	CHECK(complete.size() > prefix.size());
	// Every possible incomplete byte prefix of the publishing frame.
	for (size_t i = prefix.size(); i < complete.size(); ++i) {
		Write(candidate, complete.substr(0, i));
		Store recovered(candidate.string());
		CHECK(recovered.Head("main") == base);
		CHECK(recovered.GetCommit(next).parents == (std::vector<Hash>{base}));
		CHECK(fs::file_size(candidate) == prefix.size());
		recovered.Advance("main", base, next);
		CHECK(Read(candidate) == complete);
	}
	Write(candidate, complete);
	{
		Store recovered(candidate.string());
		CHECK(recovered.Head("main") == next);
	}
	auto damaged = complete;
	damaged[prefix.size() + 5] ^= 1;
	Write(candidate, damaged);
	Reject([&] { Store store(candidate.string()); }, "invalid frame header");
	CHECK(Read(candidate) == damaged);
	damaged = complete;
	damaged[prefix.size() + 44] ^= 1;
	Write(candidate, damaged);
	Reject([&] { Store store(candidate.string()); }, "checksum mismatch");
	CHECK(Read(candidate) == damaged);
	Write(candidate, "not a DVCS file");
	Reject([&] { Store store(candidate.string()); }, "store header");
	CHECK(Read(candidate) == "not a DVCS file");
	std::cout << "PASS: " << complete.size() - prefix.size()
	          << " interrupted ref-publication prefixes; complete corruption rejected\n";
}
void ChunkRecovery(const fs::path &path, const fs::path &candidate) {
	std::string prefix, complete;
	Hash id;
	{
		Store store(path.string());
		store.PutChunk("prior");
		prefix = Read(path);
		id = store.PutChunk("new chunk");
		complete = Read(path);
	}
	for (size_t i = prefix.size(); i < complete.size(); ++i) {
		Write(candidate, complete.substr(0, i));
		Store recovered(candidate.string());
		CHECK(recovered.ChunkCount() == 1);
		CHECK(recovered.PutChunk("new chunk") == id);
		CHECK(Read(candidate) == complete);
	}
	std::cout << "PASS: " << complete.size() - prefix.size() << " interrupted chunk prefixes\n";
}
void CommitRecovery(const fs::path &path, const fs::path &candidate) {
	std::string prefix, complete;
	Hash root, base, next;
	{
		Store store(path.string());
		root = store.PutChunk("root");
		base = store.PutCommit({root, {}, 1, "", "base"});
		store.Advance("main", std::nullopt, base);
		prefix = Read(path);
		next = store.PutCommit({root, {base}, 2, "", "next"});
		complete = Read(path);
	}
	for (size_t i = prefix.size(); i < complete.size(); ++i) {
		Write(candidate, complete.substr(0, i));
		Store recovered(candidate.string());
		CHECK(recovered.Head("main") == base);
		CHECK(recovered.CommitCount() == 1);
		CHECK(recovered.PutCommit({root, {base}, 2, "", "next"}) == next);
		CHECK(Read(candidate) == complete);
	}
	std::cout << "PASS: " << complete.size() - prefix.size() << " interrupted commit prefixes\n";
}
void ProcessExit(const fs::path &path) {
	const auto child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		try {
			Store store(path.string());
			auto id = store.PutCommit({store.PutChunk("durable"), {}, 1, "", ""});
			store.Advance("main", std::nullopt, id);
			_exit(0); // no Store destructor
		} catch (...) {
			_exit(1);
		}
	}
	int status = 0;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	Store reopened(path.string());
	CHECK(reopened.Head("main").has_value());
	CHECK(reopened.GetChunk(reopened.GetCommit(*reopened.Head("main")).root) == "durable");
	std::cout << "PASS: process exit without destructor after durable publication\n";
}
void Determinism(const fs::path &a, const fs::path &b) {
	Store one(a.string());
	Store two(b.string());
	auto first = one.PutChunk("hello");
	two.PutChunk("unrelated");
	auto second = two.PutChunk("hello");
	CHECK(first == second);
	// Independent SHA-256 test vector for the typed bytes Bhello.
	CHECK(first == "ddf70c0c6988fbd12363ff6713dc672531b3fb6082b3329d114779cea6926361");
	CHECK(one.PutCommit({first, {}, 12, "author", "message"}) ==
	      two.PutCommit({second, {}, 12, "author", "message"}));
	std::cout << "PASS: independent SHA-256 vector and insertion-order-independent IDs\n";
}

void ReadOnly(const fs::path &path, const fs::path &missing) {
	Hash chunk, commit;
	{
		Store writer(path.string());
		chunk = writer.PutChunk("history");
		commit = writer.PutCommit({chunk, {}, 1, "", ""});
		writer.Advance("main", std::nullopt, commit);
		Reject([&] { Store reader(path.string(), StoreAccess::READ_ONLY); }, "lock store");
	}
	const auto original = Read(path);
	{
		Store first(path.string(), StoreAccess::READ_ONLY);
		Store second(path.string(), StoreAccess::READ_ONLY);
		CHECK(first.Head("main") == commit && second.GetChunk(chunk) == "history");
		Reject([&] { first.PutChunk("history"); }, "read-only");
		Reject([&] { first.PutChunk("new"); }, "read-only");
		Reject([&] { first.PutCommit({chunk, {}, 1, "", ""}); }, "read-only");
		Reject([&] { first.PutManifestNode({}); }, "read-only");
		Reject([&] { first.PutCheckpoint({}); }, "read-only");
		Reject([&] { first.Advance("main", commit, commit); }, "read-only");
		Reject([&] { Store writer(path.string()); }, "lock store");
	}
	CHECK(Read(path) == original);
	Reject([&] { Store reader(missing.string(), StoreAccess::READ_ONLY); }, "open store");
	CHECK(!fs::exists(missing));
	Write(path, original + "incomplete");
	Reject([&] { Store reader(path.string(), StoreAccess::READ_ONLY); }, "incomplete tail");
	CHECK(Read(path) == original + "incomplete");
	{ Store repair(path.string()); CHECK(repair.Head("main") == commit); }
	CHECK(Read(path) == original);
	std::cout << "PASS: shared read-only access, immutable archive, writer exclusion, no recovery mutation\n";
}

} // namespace

int main() {
	try {
		Temp temp;
		ReadOnly(temp.path / "read-only", temp.path / "missing");
		Graph(temp.path / "graph");
		Recovery(temp.path / "recovery", temp.path / "candidate");
		ChunkRecovery(temp.path / "chunk", temp.path / "candidate");
		CommitRecovery(temp.path / "commit", temp.path / "candidate");
		ProcessExit(temp.path / "process");
		Determinism(temp.path / "a", temp.path / "b");
		std::cout << "All M0 tests passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
