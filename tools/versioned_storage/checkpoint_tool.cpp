#include "checkpoint_archive.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace duckdb_vcs;

uint64_t Number(const std::string &value) {
	if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
		throw std::runtime_error("expected unsigned integer");
	}
	size_t end = 0;
	const auto result = std::stoull(value, &end);
	if (end != value.size()) {
		throw std::runtime_error("invalid unsigned integer");
	}
	return result;
}
void Usage() {
	std::cerr << "checkpoint_tool capture STORE DB BRANCH TIMESTAMP\n"
	          << "checkpoint_tool restore STORE COMMIT OUTPUT\n"
	          << "checkpoint_tool read STORE COMMIT OFFSET LENGTH\n"
	          << "checkpoint_tool inspect STORE COMMIT\n"
	          << "checkpoint_tool diff STORE BEFORE AFTER\n"
	          << "checkpoint_tool resolve STORE BRANCH\n";
}
} // namespace

int main(int argc, char *argv[]) {
	try {
		if (argc < 4) {
			Usage();
			return 2;
		}
		const std::string command = argv[1];
		const bool valid = (command == "capture" && argc == 6) || (command == "restore" && argc == 5) ||
		                   (command == "read" && argc == 6) || (command == "inspect" && argc == 4) ||
		                   (command == "diff" && argc == 5) || (command == "resolve" && argc == 4);
		if (!valid) {
			Usage();
			return 2;
		}
		Store store(argv[2], command == "capture" ? StoreAccess::READ_WRITE : StoreAccess::READ_ONLY);
		CheckpointArchive archive(store);
		if (command == "capture") {
			const auto timestamp = Number(argv[5]);
			const auto head = store.Head(argv[4]);
			const auto previous = head ? std::optional<Hash>(store.GetCommit(*head).root) : std::nullopt;
			const auto root = archive.Capture(argv[3], previous);
			const auto id = store.PutCommit({root, head ? std::vector<Hash>{*head} : std::vector<Hash>{},
			                                 timestamp, "checkpoint_tool", "capture native checkpoint"});
			store.Advance(argv[4], head, id);
			std::cout << id << '\n';
		} else if (command == "resolve") {
			const auto head = store.Head(argv[3]);
			if (!head) throw std::runtime_error("unknown branch");
			// Only typed native checkpoints can be addressed by the filesystem.
			store.GetCheckpoint(store.GetCommit(*head).root);
			std::cout << "vcs://archive/" << *head << ".duckdb\n";
		} else {
			const auto root = store.GetCommit(argv[3]).root;
			const auto descriptor = store.GetCheckpoint(root);
			if (command == "restore") {
				archive.Restore(root, argv[4]);
			} else if (command == "read") {
				const auto count = Number(argv[5]);
				if (count > 64 * 1024 * 1024) {
					throw std::runtime_error("read exceeds 64 MiB request limit");
				}
				const auto data = archive.Read(root, Number(argv[4]), static_cast<size_t>(count));
				std::cout.write(data.data(), static_cast<std::streamsize>(data.size()));
			} else if (command == "inspect") {
				std::cout << "{\"descriptor\":\"" << root << "\",\"header\":\"" << descriptor.header
				          << "\",\"manifest\":\"" << descriptor.manifest << "\",\"file_size\":" << descriptor.file_size
				          << ",\"block_size\":" << descriptor.block_size
				          << ",\"native_block_count\":" << descriptor.native_block_count
				          << ",\"iteration\":" << descriptor.iteration << ",\"metadata_root\":" << descriptor.metadata_root
				          << ",\"active_header\":" << descriptor.active_header
				          << ",\"storage_version\":" << descriptor.storage_version
				          << ",\"data_chunks\":" << store.ChunkCount()
				          << ",\"manifest_nodes\":" << store.ManifestNodeCount() << "}\n";
			} else {
				const auto after = store.GetCheckpoint(store.GetCommit(argv[4]).root);
				if (descriptor.block_size != after.block_size) {
					throw std::runtime_error("physical diff requires equal block sizes");
				}
				BlockManifest manifest(store);
				const auto diff = manifest.Diff(descriptor.manifest, after.manifest);
				size_t added = 0, removed = 0, changed = 0;
				for (const auto &entry : diff.changes) {
					if (!entry.before) {
						++added;
					} else if (!entry.after) {
						++removed;
					} else {
						++changed;
					}
				}
				std::cout << "{\"added\":" << added << ",\"removed\":" << removed << ",\"changed\":" << changed
				          << ",\"visited\":" << diff.visited << ",\"header_changed\":"
				          << (descriptor.header == after.header ? "false" : "true") << "}\n";
			}
		}
		if (!std::cout) {
			throw std::runtime_error("checkpoint output failed");
		}
		return 0;
	} catch (const std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
