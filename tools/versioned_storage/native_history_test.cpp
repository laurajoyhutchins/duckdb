#include "versioned_file_system.hpp"
#include "checkpoint_archive.hpp"
#include "duckdb.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/main/context.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace duckdb;
using namespace duckdb_vcs;

namespace {
void Check(bool value, const char *message) {
	if (!value) {
		throw std::runtime_error(message);
	}
}
template <class F>
void Reject(F action) {
	try {
		action();
	} catch (const std::exception &) {
		return;
	}
	throw std::runtime_error("expected read-only or invalid path rejection");
}
void SQL(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	result->Complete();
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
}
int64_t Scalar(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	result->Complete();
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
	auto rows = result->Fetch();
	Check(rows && rows->size() == 1, "expected one row");
	return rows->GetValue(0, 0).GetValue<int64_t>();
}
std::string Bytes(const fs::path &path) {
	std::ifstream in(path, std::ios::binary);
	Check(in.good(), "read fixture");
	return std::string(std::istreambuf_iterator<char>(in), {});
}
struct Temp {
	Temp() {
		char pattern[] = "/tmp/duckdb-vcs-native-XXXXXX";
		auto dir = mkdtemp(pattern);
		Check(dir != nullptr, "temporary directory");
		path = dir;
	}
	~Temp() {
		std::error_code error;
		fs::remove_all(path, error);
	}
	fs::path path;
};
void History(idx_t block_size) {
	Temp temp;
	const auto source = temp.path / "source.duckdb";
	const auto store_path = temp.path / "archive.dvcs";
	duckdb_vcs::Hash a, b, opaque;
	std::string before, after;
	{
		DBConfig config;
		config.SetOptionByName("default_block_size", Value::UBIGINT(block_size));
		DuckDB db(source.string(), &config);
		Connection con(db);
		SQL(con, "CREATE TABLE items(id BIGINT PRIMARY KEY, label VARCHAR)");
		SQL(con, "INSERT INTO items SELECT i, md5(i::VARCHAR) FROM range(50000) r(i)");
		SQL(con, "CREATE VIEW summary AS SELECT count(*) n FROM items");
		SQL(con, "CHECKPOINT");
	}
	before = Bytes(source);
	{
		duckdb_vcs::Store store(store_path.string());
		CheckpointArchive archive(store);
		a = store.PutCommit({archive.Capture(source.string()), {}, 1, "", "initial"});
		store.Advance("main", std::nullopt, a);
	}
	{
		DuckDB db(source.string());
		Connection con(db);
		SQL(con, "DELETE FROM items WHERE id < 100");
		SQL(con, "UPDATE items SET label='revised' WHERE id=142");
		SQL(con, "ALTER TABLE items ADD COLUMN verified BOOLEAN DEFAULT true");
		SQL(con, "CHECKPOINT");
	}
	after = Bytes(source);
	{
		duckdb_vcs::Store store(store_path.string());
		CheckpointArchive archive(store);
		b = store.PutCommit({archive.Capture(source.string(), store.GetCommit(a).root), {a}, 2, "", "revised"});
		store.Advance("main", a, b);
		opaque = store.PutCommit({store.PutChunk("not a checkpoint"), {}, 3, "", "opaque"});
	}
	fs::remove(source);
	const auto original = Bytes(store_path);
	const string first = "vcs://archive/" + a + ".duckdb";
	const string second = "vcs://archive/" + b + ".duckdb";
	{
		DuckDB db(nullptr);
		Connection con(db);
		Context context(*db.instance);
		auto handler = MakeVersionedFileSystem(store_path.string());
		auto &raw = *handler;
		VirtualFileSystem::Get(*db.instance).RegisterSubSystem(std::move(handler));
		const auto read = FileFlags::FILE_FLAGS_READ;
		auto handle = raw.OpenFile(context, first, read);
		auto other = raw.OpenFile(context, second, read);
		Check(other && other->GetFileSize() == after.size(), "new revision size");
		Check(handle && handle->GetFileSize() == before.size(), "revision size");
		std::string cross(30, '\0');
		handle->Read(cross.data(), cross.size(), CHECKPOINT_HEADER_SIZE - 5);
		Check(cross == before.substr(CHECKPOINT_HEADER_SIZE - 5, cross.size()), "cross-header read");
		handle->Read(cross.data(), cross.size(), CHECKPOINT_HEADER_SIZE + block_size - 5);
		Check(cross == before.substr(CHECKPOINT_HEADER_SIZE + block_size - 5, cross.size()), "cross-block read");
		handle->Seek(before.size() - 3);
		Check(handle->Read(cross.data(), cross.size()) == 3 && cross.substr(0, 3) == before.substr(before.size() - 3), "short sequential read");
		Check(handle->Read(cross.data(), cross.size()) == 0, "EOF");
		Reject([&] { handle->Read(cross.data(), cross.size(), before.size() - 1); });
		Reject([&] { raw.OpenFile(context, first, FileFlags::FILE_FLAGS_WRITE); });
		Reject([&] { raw.Write(*handle, cross.data(), 1, 0); });
		Reject([&] { raw.Truncate(*handle, 0); });
		Reject([&] { raw.RemoveFile(context, first); });
		Check(!raw.FileExists(context, first + ".wal"), "no WAL sidecars");
		Check(!raw.OpenFile(context, first + ".wal", read | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS), "no virtual WAL");
		Check(!raw.FileExists(context, "vcs://archive/../../source.duckdb"), "no path traversal");
		Check(!raw.FileExists(context, "vcs://archive/" + string(64, '0') + ".duckdb"), "unknown commit");
		Reject([&] { raw.OpenFile(context, "vcs://archive/" + opaque + ".duckdb", read); });
		// Positioned reads on the same handle must not change the sequential cursor.
		handle->Seek(13);
		auto verify = [](FileHandle &file, const std::string &reference) {
			for (size_t i = 0; i < 128; ++i) {
				const auto offset = (i * 16381) % (reference.size() - 257);
				std::string actual(257, '\0');
				file.Read(actual.data(), actual.size(), offset);
				Check(actual == reference.substr(offset, actual.size()), "concurrent positioned read mismatch");
			}
		};
		auto reader_one = std::async(std::launch::async, verify, std::ref(*handle), std::cref(before));
		auto reader_two = std::async(std::launch::async, verify, std::ref(*handle), std::cref(before));
		auto reader_three = std::async(std::launch::async, verify, std::ref(*other), std::cref(after));
		reader_one.get();
		reader_two.get();
		reader_three.get();
		Check(handle->SeekPosition() == 13, "positional read changed sequential cursor");
		handle->Close();
		Reject([&] { handle->Read(cross.data(), 1, 0); });
		SQL(con, "ATTACH '" + first + "' AS rev_a (READ_ONLY)");
		SQL(con, "ATTACH '" + second + "' AS rev_b (READ_ONLY)");
		Check(Scalar(con, "SELECT n FROM rev_a.summary") == 50000, "old snapshot rows");
		Check(Scalar(con, "SELECT n FROM rev_b.summary") == 49900, "new snapshot rows");
		Check(Scalar(con, "SELECT count(*) FROM rev_a.items WHERE id=142 AND label=md5('142')") == 1, "historical point lookup");
		Check(Scalar(con, "SELECT count(*) FROM rev_b.items WHERE id=142 AND label='revised' AND verified") == 1, "revised point lookup and schema");
		Check(Scalar(con, "SELECT count(*) FROM rev_a.items a JOIN rev_b.items b USING(id) WHERE a.label<>b.label") == 1, "cross-revision join");
		Reject([&] { SQL(con, "DELETE FROM rev_a.items"); });
		SQL(con, "DETACH rev_a");
		Reject([&] { SQL(con, "ATTACH '" + first + "' AS rw (READ_WRITE)"); });
		Reject([&] { duckdb_vcs::Store writer(store_path.string()); });
	}
	Check(Bytes(store_path) == original, "archive was mutated");
	Check(!fs::exists(source), "source was recreated");
	Check(fs::is_regular_file(store_path) && std::distance(fs::directory_iterator(temp.path), fs::directory_iterator()) == 1,
	      "unexpected restored files or WALs");
	std::cout << "PASS: direct historical SQL, cross-revision join, immutable archive; block size " << block_size << '\n';
}
} // namespace

int main() {
	try {
		History(16384);
		History(262144);
		return 0;
	} catch (const std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
