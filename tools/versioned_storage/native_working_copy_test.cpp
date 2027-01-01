// RED contract tests for the native writable integration (M2c). No production
// stubs: the two declared entry points must be implemented before linking.
#include "checkpoint_archive.hpp"
#include "versioned_file_system.hpp"
#include "duckdb.hpp"
#include "duckdb/common/virtual_file_system.hpp"

#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

namespace duckdb_vcs {
// Provisional internal host/test contract. Move declarations into the actual
// writable backend header when implementing. Hooks are test-build-only and
// must run AFTER the real named durability transition, never simulate success.
enum class WorkingCopyPhase {
	WAL_START, BLOCKS_SYNCED, HEADER_SYNCED, WORKING_GENERATION_SYNCED, WAL_FINISHED, COMMIT_SYNCED, REF_SYNCED
};
using WorkingCopyFaultHook = std::function<void(WorkingCopyPhase)>;
duckdb::unique_ptr<duckdb::BaseFileSystem> MakeWritableVersionedFileSystem(
    const std::string &archive, const std::string &branch, WorkingCopyFaultHook hook = {});
Hash PublishWorkingCopy(duckdb::Connection &connection, const std::string &catalog, const Hash &expected,
                        uint64_t timestamp, const std::string &author, const std::string &message);
} // namespace duckdb_vcs

namespace {
namespace fs = std::filesystem;
using duckdb::Connection;
using duckdb::DuckDB;
using duckdb_vcs::CheckpointArchive;
using duckdb_vcs::Hash;
using duckdb_vcs::Store;
using duckdb_vcs::StoreAccess;
using duckdb_vcs::WorkingCopyPhase;

void Check(bool condition, const char *message) {
	if (!condition) throw std::runtime_error(message);
}
template <class F>
void Reject(F action, const char *description) {
	try { action(); } catch (const std::exception &) { return; }
	throw std::runtime_error(std::string("expected rejection: ") + description);
}
void SQL(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	result->Complete();
	if (result->HasError()) throw std::runtime_error(result->GetError());
}
int64_t Scalar(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	result->Complete();
	if (result->HasError()) throw std::runtime_error(result->GetError());
	auto chunk = result->Fetch();
	Check(chunk && chunk->size() == 1 && chunk->ColumnCount() == 1, "scalar result expected");
	return chunk->GetValue(0, 0).GetValue<int64_t>();
}
struct Fixture {
	fs::path directory, archive;
	Hash base;
	explicit Fixture(uint64_t block_size = 16384) {
		char pattern[] = "/tmp/duckdb-vcs-working-XXXXXX";
		auto temp = mkdtemp(pattern);
		Check(temp != nullptr, "mkdtemp");
		directory = temp;
		archive = directory / "repo.dvcs";
		const auto source = directory / "base.duckdb";
		try {
			{
				duckdb::DBConfig config;
				config.SetOptionByName("default_block_size", duckdb::Value::UBIGINT(block_size));
				DuckDB db(source.string(), &config);
				Connection con(db);
				SQL(con, "CREATE TABLE items(id BIGINT PRIMARY KEY, n BIGINT CHECK(n>=0))");
				SQL(con, "INSERT INTO items VALUES (1, 10), (2, 20)");
				SQL(con, "CHECKPOINT");
			}
			{
				Store store(archive.string());
				CheckpointArchive capture(store);
				base = store.PutCommit({capture.Capture(source.string()), {}, 1, "test", "base"});
				store.Advance("main", std::nullopt, base);
			}
			fs::remove(source);
		} catch (...) { fs::remove_all(directory); throw; }
	}
	~Fixture() { std::error_code error; fs::remove_all(directory, error); }
	Hash Head() const {
		Store store(archive.string(), StoreAccess::READ_ONLY);
		return store.Head("main").value();
	}
	void Mount(DuckDB &db, Connection &con, duckdb_vcs::WorkingCopyFaultHook hook = {}) const {
		auto fs = duckdb_vcs::MakeWritableVersionedFileSystem(archive.string(), "main", std::move(hook));
		duckdb::VirtualFileSystem::Get(*db.instance).RegisterSubSystem(std::move(fs));
		SQL(con, "ATTACH 'vcs://archive/working.duckdb' AS work (READ_WRITE)");
	}
	int64_t HistoricalSum(const Hash &id) const {
		DuckDB db(nullptr);
		Connection con(db);
		duckdb::VirtualFileSystem::Get(*db.instance).RegisterSubSystem(duckdb_vcs::MakeVersionedFileSystem(archive.string()));
		SQL(con, "ATTACH 'vcs://archive/" + id + ".duckdb' AS history (READ_ONLY)");
		return Scalar(con, "SELECT sum(n) FROM history.items");
	}
};

void Transactions(uint64_t block_size) {
	Fixture fixture(block_size);
	Hash revision;
	{
		DuckDB db(nullptr);
		Connection con(db);
		fixture.Mount(db, con);
		Check(Scalar(con, "SELECT sum(n) FROM work.items") == 30, "working copy did not start at base");
		SQL(con, "BEGIN");
		SQL(con, "UPDATE work.items SET n=999 WHERE id=1");
		Reject([&] { duckdb_vcs::PublishWorkingCopy(con, "work", fixture.base, 2, "test", "active SQL transaction"); }, "publish during transaction");
		SQL(con, "ROLLBACK");
		Check(Scalar(con, "SELECT sum(n) FROM work.items") == 30, "rollback leaked into working copy");
		SQL(con, "BEGIN");
		SQL(con, "UPDATE work.items SET n=11 WHERE id=1");
		SQL(con, "INSERT INTO work.items VALUES (3, 30)");
		SQL(con, "COMMIT");
		Reject([&] { SQL(con, "INSERT INTO work.items VALUES (3, 999)"); }, "primary key violation");
		SQL(con, "CHECKPOINT work");
		Check(Scalar(con, "SELECT sum(n) FROM work.items") == 61, "transaction result");
		Reject([&] { Store second_writer(fixture.archive.string()); }, "exclusive native writer");
	}
	Check(fixture.Head() == fixture.base, "SQL commit/checkpoint moved VCS ref");
	{
		DuckDB db(nullptr);
		Connection con(db);
		fixture.Mount(db, con);
		Check(Scalar(con, "SELECT sum(n) FROM work.items") == 61, "clean reopen lost acknowledged data");
		Reject([&] { duckdb_vcs::PublishWorkingCopy(con, "work", Hash(64, '0'), 2, "test", "stale ref"); }, "stale branch CAS");
		revision = duckdb_vcs::PublishWorkingCopy(con, "work", fixture.base, 3, "test", "explicit commit");
		Check(revision != fixture.base, "explicit revision unchanged");
	}
	Check(fixture.Head() == revision, "explicit publication did not advance the ref");
	{
		Store store(fixture.archive.string(), StoreAccess::READ_ONLY);
		Check(store.GetCommit(revision).parents == std::vector<Hash>{fixture.base}, "wrong parent");
	}
	Check(fixture.HistoricalSum(fixture.base) == 30 && fixture.HistoricalSum(revision) == 61,
	      "history mutated or published incomplete working image");
}

void CrashWithoutCheckpoint() {
	Fixture fixture;
	const auto child = fork();
	Check(child >= 0, "fork");
	if (child == 0) {
		try {
			DuckDB db(nullptr); Connection con(db); fixture.Mount(db, con);
			SQL(con, "INSERT INTO work.items VALUES (3, 30)"); // acknowledged auto-commit
			SQL(con, "BEGIN"); SQL(con, "INSERT INTO work.items VALUES (4, 40)"); // uncommitted
			_exit(0); // deliberately bypass destructors/checkpoint on close
		} catch (...) { _exit(91); }
	}
	int status = 0;
	Check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child setup failed");
	Check(fixture.Head() == fixture.base, "crashed SQL transaction moved VCS ref");
	{
		DuckDB db(nullptr); Connection con(db); fixture.Mount(db, con);
		Check(Scalar(con, "SELECT sum(n) FROM work.items") == 60, "WAL replay lost acknowledged or leaked uncommitted data");
		Check(Scalar(con, "SELECT count(*) FROM work.items") == 3, "duplicate/missing replay rows");
	}
	Check(fixture.HistoricalSum(fixture.base) == 30, "base mutated by recovery");
}

void CrashAt(WorkingCopyPhase phase) {
	Fixture fixture;
	const auto child = fork();
	Check(child >= 0, "fork");
	if (child == 0) {
		try {
			bool armed = false;
			DuckDB db(nullptr); Connection con(db);
			fixture.Mount(db, con, [&](WorkingCopyPhase reached) { if (armed && reached == phase) _exit(86); });
			SQL(con, "INSERT INTO work.items VALUES (3, 30)"); // acknowledged before any injection
			armed = true;
			duckdb_vcs::PublishWorkingCopy(con, "work", fixture.base, 2, "test", "crash probe");
			_exit(92); // hook was not reached: FAIL, not an artificial pass
		} catch (...) { _exit(91); }
	}
	int status = 0;
	Check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 86, "real durability hook did not fire");
	const auto head = fixture.Head();
	if (phase == WorkingCopyPhase::REF_SYNCED) {
		Check(head != fixture.base, "durable ref lost");
		Check(fixture.HistoricalSum(head) == 60, "published ref points to incomplete checkpoint");
	} else {
		Check(head == fixture.base, "unpublished revision became visible");
	}
	{
		DuckDB db(nullptr); Connection con(db); fixture.Mount(db, con);
		Check(Scalar(con, "SELECT sum(n) FROM work.items") == 60, "crash lost acknowledged data");
		Check(Scalar(con, "SELECT count(*) FROM work.items") == 3, "replay duplicated or lost row");
	}
	Check(fixture.HistoricalSum(fixture.base) == 30, "immutable parent changed after crash");
}
} // namespace

int main(int argc, char **argv) {
	try {
		const std::string which = argc == 2 ? argv[1] : "all";
		if (which == "transactions" || which == "all") { Transactions(16384); Transactions(262144); }
		if (which == "wal" || which == "all") CrashWithoutCheckpoint();
		if (which == "crash" || which == "all") {
			for (auto phase : {WorkingCopyPhase::WAL_START, WorkingCopyPhase::BLOCKS_SYNCED,
			                   WorkingCopyPhase::HEADER_SYNCED, WorkingCopyPhase::WORKING_GENERATION_SYNCED,
			                   WorkingCopyPhase::WAL_FINISHED, WorkingCopyPhase::COMMIT_SYNCED,
			                   WorkingCopyPhase::REF_SYNCED}) CrashAt(phase);
		}
		Check(which == "all" || which == "transactions" || which == "wal" || which == "crash", "unknown suite");
		std::cout << "PASS: native writable working copy " << which << '\n';
		return 0;
	} catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
