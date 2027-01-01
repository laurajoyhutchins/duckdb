# Experimental versioned storage — M0/M1/M2 checkpoint bridge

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
  typed checkpoint descriptor (M2), depth-zero manifest root (M1), or opaque
  root chunk (legacy M0), up to eight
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
* D: one byte D, length-prefixed header chunk hash and manifest root hash,
  followed by nine u64le fields: file size, native block allocation size,
  native header block count, iteration, metadata root, free-list pointer,
  active header (1 or 2), main storage version, raw compatibility version.
  The header bytes must be exactly 12,288 bytes; the stored manifest must
  cover every physical block ID in order, with exact allocation lengths.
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
stores containing the new M record type; likewise M0/M1 readers reject
M2 D records. Do not open a newer archive with an older binary. There is no format stability guarantee.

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

## M2 checkpoint bridge (not yet a native BlockManager)

The checkpoint archive captures a **closed, quiescent, unencrypted**
DuckDB 2.x native database file. It preserves all three native 4096-byte
headers and all physical blocks, including free/trailing allocated blocks.
The capture validates the main magic, plaintext flags, modern main header
version 999, all three native header checksums, highest-iteration header
selection (second wins ties), allocation geometry and packed metadata
pointer bounds. The native checksum formula is from the fork's
`src/common/checksum.cpp` (64-bit word-aligned case); DuckDB itself remains
the oracle for deeper native catalog/data integrity.

A typed D descriptor links the header chunk and dense block manifest. It
records the opaque native checkpoint metadata/free-list pointers and
raw compatibility version; these are preserved, not reinterpreted.
Every descriptor is validated against its actual header bytes and all
block references at insertion and replay. Subsequent captures inherit
the previous manifest when block sizes match, removing trailing IDs on
shrink. Source data is read end-to-end, but existing chunks and unchanged
manifest subtrees are deduplicated. The capture checks for WAL sidecars,
takes a cooperative POSIX read lock, and checks file identity, size,
timestamps and header bytes again before descriptor publication. No active
writer or external file mutation is supported. This is not an online
checkpoint or a replica of DuckDB's transaction lock.

`CheckpointArchive::Read` supports exact byte-range reads from immutable
checkpoint images through the Merkle manifest. `Restore` streams blocks
to a sibling staging file, synchronizes it and links it into place without
overwriting an existing destination. A failed final directory sync can
leave a complete destination; callers must inspect it before retrying.
A crash before publication can leave an orphan staging file. Restore is
a full materialization, not lazy direct SQL reads from archive storage.

The demonstration CLI is separate from DuckDB:
    
    make -C tools/versioned_storage build/checkpoint_tool
    checkpoint_tool capture STORE DB BRANCH TIMESTAMP
    checkpoint_tool restore STORE COMMIT OUTPUT
    checkpoint_tool inspect STORE COMMIT
    checkpoint_tool read STORE COMMIT OFFSET LENGTH
    checkpoint_tool diff STORE BEFORE AFTER

The command prints the commit ID on capture. Supply the binary path
`tools/versioned_storage/build/checkpoint_tool` when it is not in PATH.
The archive remains single-opener. Use closed, checkpointed DB files,
and never replace an in-use source database with a restored historical file.

### Native qualification

Run with an installed DuckDB 2.x Python package:
    
    make -C tools/versioned_storage test-native

This test uses independent native SQL execution and checkpoints for block
sizes 262144 and 16384, captures and restores historical revisions, compares
full file bytes/SHA-256, reads arbitrary cross-boundary ranges, compares
all queried table rows, schemas, indexes and views, and attaches restored
old/new snapshots read-only in one DuckDB connection for joins. It rejects
WAL sidecars, a live native writer lock and corrupted/misaligned headers,
and tests no-clobber restore.
The standalone C++ suite additionally checks descriptor geometry/coverage,
shrink and every incomplete byte prefix of descriptor/commit/ref publication.

This proves native file compatibility by restoration, not a native
version-aware DuckDB storage backend. No DuckDB core files are modified.
Direct mounting and querying from archive blocks without materialization,
writable branch-local checkpoints, and the fork's full build/regression
suite are still required to complete the original M2 integration goal.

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
M2 checkpoint bridge adds typed descriptors and qualifies native restored
checkpoints; integrating a revision-aware native block/file manager for
direct archive reads remains the M2 follow-up. Before production qualification, add crash/fault injection
beyond byte truncation and run the upstream DuckDB test suite.
