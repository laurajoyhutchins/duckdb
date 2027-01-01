# Experimental versioned storage — M0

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
  root chunk, up to eight distinct existing parent commits (in parent
  order), an unsigned 64-bit caller-provided timestamp, author and message.
  A root chunk is not yet a traversable manifest.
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
* C: one byte C, length-prefixed root hash, parent count u64le, ordered
  length-prefixed parent hashes, timestamp u64le, length-prefixed author,
  length-prefixed message.
* R: one byte R, length-prefixed branch name, expected prior hash (empty
  for absent), and next commit hash.

Lengths are unsigned 64-bit little endian; stored hash fields are 64
lowercase ASCII hex bytes. Commit parents must precede children on disk.
Every durable ref record must reference an existing commit and satisfy
its expectation during replay. There is no format stability guarantee.

## Reference and scope

DoltLite is the architectural reference for a content-addressed single-file
store, commits and named refs (see its src/chunk_store.h, src/chunk_refs.h,
and src/doltlite_commit.c). This prototype implements these concepts
independently in C++; it does not copy DoltLite code or use its file format.
DuckDB's native checkpoint and columnar-storage code is the integration
target. See src/storage/checkpoint_manager.cpp and
src/include/duckdb/storage/block_manager.hpp.

M0 deliberately keeps all payloads and decoded commits in memory and
replays the complete log at open. No garbage collection, persistent
block manifest, multi-reader support, SQL, row-level merging, remotes,
Windows support, or production performance guarantee is implemented.
Next: persistent block-ID to chunk-ID mapping with immutable roots,
bounded-memory indexing and native checkpoint integration. Before
qualification, add crash/fault injection beyond byte truncation and
the upstream DuckDB test suite.
