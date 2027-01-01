#include "block_manifest.hpp"

#include <stdexcept>

namespace duckdb_vcs {
namespace {

size_t Slot(BlockId id, uint8_t depth) {
	return static_cast<size_t>((id >> (4 * (15 - depth))) & 15);
}

bool Occupied(const ManifestNode &node) {
	for (const auto &child : node.children) {
		if (child) {
			return true;
		}
	}
	return false;
}
} // namespace

BlockManifest::BlockManifest(Store &store) : store(store) {
}

Hash BlockManifest::Empty() {
	return store.PutManifestNode(ManifestNode {});
}

void BlockManifest::CheckRoot(const Hash &root) const {
	if (store.GetManifestNode(root).depth != 0) {
		throw std::runtime_error("manifest root must have depth zero");
	}
}

std::optional<Hash> BlockManifest::Lookup(const Hash &root, BlockId id) const {
	CheckRoot(root);
	std::optional<Hash> current = root;
	for (uint8_t depth = 0; depth < 16 && current; ++depth) {
		const auto node = store.GetManifestNode(*current);
		current = node.children[Slot(id, depth)];
	}
	return current;
}

std::optional<std::string> BlockManifest::Read(const Hash &root, BlockId id) const {
	const auto hash = Lookup(root, id);
	if (!hash) {
		return std::nullopt;
	}
	return store.GetChunk(*hash);
}

Hash BlockManifest::Write(const Hash &root, BlockId id, const std::string &bytes) {
	CheckRoot(root);
	return Set(root, id, store.PutChunk(bytes));
}

Hash BlockManifest::Set(const Hash &root, BlockId id, const Hash &chunk) {
	CheckRoot(root);
	return Rewrite(root, 0, id, chunk).value();
}

Hash BlockManifest::Erase(const Hash &root, BlockId id) {
	CheckRoot(root);
	return Rewrite(root, 0, id, std::nullopt).value();
}

std::optional<Hash> BlockManifest::Rewrite(const std::optional<Hash> &prior, uint8_t depth, BlockId id,
                                           const std::optional<Hash> &replacement) {
	if (!prior && !replacement) {
		return std::nullopt;
	}
	ManifestNode node;
	node.depth = depth;
	if (prior) {
		node = store.GetManifestNode(*prior);
	}
	auto &child = node.children[Slot(id, depth)];
	const auto next = depth == 15 ? replacement : Rewrite(child, depth + 1, id, replacement);
	if (prior && next == child) {
		return prior;
	}
	child = next;
	// Empty non-root nodes are pruned. The empty root has a canonical ID.
	if (depth != 0 && !Occupied(node)) {
		return std::nullopt;
	}
	return store.PutManifestNode(node);
}

BlockDiff BlockManifest::Diff(const Hash &before, const Hash &after) const {
	CheckRoot(before);
	CheckRoot(after);
	BlockDiff result;
	DiffNodes(before, after, 0, 0, result);
	return result;
}

void BlockManifest::DiffNodes(const std::optional<Hash> &before, const std::optional<Hash> &after, uint8_t depth,
                              BlockId prefix, BlockDiff &result) const {
	if (before == after) {
		return; // Entire unchanged subtree is skipped.
	}
	++result.visited;
	ManifestNode left, right;
	if (before) {
		left = store.GetManifestNode(*before);
	}
	if (after) {
		right = store.GetManifestNode(*after);
	}
	for (size_t i = 0; i < left.children.size(); ++i) {
		const auto &a = left.children[i];
		const auto &b = right.children[i];
		if (a == b) {
			continue;
		}
		const auto id = prefix | (static_cast<BlockId>(i) << (4 * (15 - depth)));
		if (depth == 15) {
			result.changes.push_back({id, a, b});
		} else {
			DiffNodes(a, b, depth + 1, id, result);
		}
	}
}

} // namespace duckdb_vcs
