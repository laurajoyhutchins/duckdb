# Experimental versioned storage — M0/M1

This is a standalone C++17 storage experiment for the DuckDB fork. It is
**not** a DuckDB storage backend, SQL extension, or supported file format.
Normal DuckDB files and builds are unchanged. A later milestone will adapt
this interface to DuckDB's BlockManager and checkpoint roots.

## Build and qualify

On Linux with a C++17 compiler, make, pkg-config and OpenSSL development
headers/libraries:

    make -C tools/versioned_storage test

The prototype uses OpenSSL EVP SHA-256 instead of introducing cryptographic
code. The production integration should evaluate DuckDB's bundled crypto
facilities and platform filesystem abstractions.

## Contract

* Chunk objects are opaque bytes. Commit objects hold one already-stored
  depth-zero manifest root (M1) or opaque root chunk (legacy M0), up to eight
  distinct existing parent commits (in parent order), an unsigned 64-bit
  caller-provided timestamp, author and message. Interior nodes cannot be
  commit roots.
* IDs are lowercase hexadecimal SHA-256 of the canonical typed record
  bytes; equal byte objects have equal IDs. Repeated writes do not add
  storage. No logical/relational canonicalization is implied.
* Named refs point to commits. Advance compares against the caller's
  expected current ref (absent for creation) before publishing. Ref
  updates can move to any existing commit; no fast-forward policy yet.
* Each append is synchronized before success is returned. Commit objects
  are written independently of branch publication, so a failed publication
  can leave unreachable objects. Complete commits never reference a
  missing root or parent.
* One exclusive opener at a time (including readers) via POSIX advisory
  file locking. No separate lock file. Cooperating processes must not
  replace, rename or truncate an open file. Not thread-safe.
* Recovery replays verified records in order, truncates an incomplete final
  frame, rejects complete corrupt frames or invalid references, and
  refuses unknown file magic. An incomplete initial file header fails closed.
  An I/O error during append poisons the handle; reopen and inspect refs
  before retrying. A failed sync may have persisted a complete frame.
* Frame checksums detect accidental corruption, not adversarial tampering.
  A truncated file ending at a complete frame cannot be detected without
  an external durable expectation. Tests simulate byte-prefix truncation;
  they do not establish arbitrary power-loss/filesystem durability.

## Experimental file representation

File magic: eight bytes `DVCSM0\r\n`. Each frame:

    OBJ1 | payload_length:u64le | SHA256(prefix) | payload | SHA256(payload)

Here prefix is the first 12 bytes of the frame. Payload is bounded to
64 MiB. SHA-256 values in frame headers and trailers are raw 32-byte values.

Payload types:

* B: one byte B followed by opaque chunk bytes.
* M: one byte M, one byte depth (0 through 15), a two-byte little-endian
  occupancy bitmap, and one 64-byte lowercase ASCII hex child hash per
  occupied slot, sorted by slot. Internal edges must refer to previously
  persisted M nodes of depth + 1; at depth 15 they must refer to B objects.
  Only a depth-zero node may be empty.
* C: one byte C, length-prefixed root hash, parent count u64le, ordered
  length-prefixed parent hashes, timestamp u64le, length-prefixed author,
  length-prefixed message.
* R: one byte R, length-prefixed branch name, expected prior hash (empty
  for absent), and next commit hash.

Lengths are unsigned 64-bit little endian; stored hash fields are 64
lowercase ASCII hex bytes. Commit parents must precede children on disk.
Every durable ref record must reference an existing commit and satisfy
its expectation during replay. M1 uses the existing frame envelope and can
read M0-only stores (including opaque-root commits). M0 readers reject
stores containing the new M record type; do not open an M1 store with an
M0 binary. There is no format stability guarantee.

## M1: immutable block manifests

A root is a sparse, fixed-depth, radix-16 Merkle trie over the complete
unsigned 64-bit block-ID space. Each level consumes one nibble, most
significant first. Slot bitmaps and child hash ordering are canonical.
Insertion order and history do not affect the ID of a given mapping.
Data bytes and manifest nodes occupy separate typed hash domains.

`BlockManifest` exposes `Empty`, `Lookup`, `Read`, `Write`, `Set`,
`Erase` and `Diff`. Read and lookup distinguish absent blocks from empty
payloads. Set reuses an existing data chunk; write hashes and stores a
payload. Erase prunes empty non-root nodes. An unchanged update returns
the prior root without appending anything. A changed block creates at
most 16 new nodes plus its data chunk (which is itself deduplicated).
Each node is persisted only after all its descendants exist. Commit and
ref publication occur after roots are durable, using the M0 protocol.

Diff skips equal subtree IDs and emits changed block IDs in ascending
order with optional before/after chunk IDs. This is a physical block
diff, not a SQL row diff. The visited counter counts differing node pairs.

The data-chunk index stores file offsets and lengths rather than holding
all payload bytes in memory. Reads fetch the payload from disk and verify
its typed digest. Recovery still scans and verifies every complete frame;
manifest nodes, commit metadata and the chunk location index remain in
memory. This is not a bounded-total-memory implementation.

The tests compare forked manifests to an independent ordered-map oracle,
verify canonical roots and exact structural sharing, reopen old and new
revisions, reject valid-checksum but invalid-reference frames, and simulate
every incomplete byte prefix of a small multi-frame revision publication.

## Reference and scope

DoltLite is the architectural reference for a content-addressed single-file
store, commits and named refs (see its src/chunk_store.h, src/chunk_refs.h,
and src/doltlite_commit.c). This prototype implements these concepts
independently in C++; it does not copy DoltLite code or use its file format.
DuckDB's native checkpoint and columnar-storage code is the integration
target. See src/storage/checkpoint_manager.cpp and
src/include/duckdb/storage/block_manager.hpp.

M1 establishes persistent block-ID to chunk-ID mapping and on-demand
payload reads. It still synchronizes each append independently; batch
publication and compact disk indexes remain future work. There is no
garbage collection, multi-reader support, SQL, row-level merging,
remotes, Windows support, or production performance guarantee.
M2: define a typed checkpoint descriptor (including the native metadata
root, block sizing and storage compatibility), integrate a revision-aware
block manager, and qualify two independently readable native DuckDB
checkpoints. Before production qualification, add crash/fault injection
beyond byte truncation and run the upstream DuckDB test suite.
