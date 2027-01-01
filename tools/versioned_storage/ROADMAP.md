# Version-controlled DuckDB: resumable implementation roadmap

Status snapshot: 2027-01-01. This document is the work queue and handoff for the
experimental versioned-storage stack. A checked qualification item refers to
executed evidence; a proposed API or design is not implemented merely because
it appears below. Keep ordinary DuckDB builds and files unchanged by default.

## Stack and branch discipline

Each PR owns one architectural capability, not one coding task. Add commits
for implementation, regression tests, fault injection, performance work,
quality checks and fixes directly to the owning PR. Keep fixes on the earliest
affected branch, propagate them forward, and merge qualified ancestors before
descendants. Preserve commit ancestry while dependent PRs remain open; do not
squash an ancestor without repairing descendant bases. Never force-push over
unreviewed work. Do not create branches for unstarted milestones unless a
separate worktree or independent review is actually needed.

```text
main
└── PR 1  vcs/m0-chunk-store              M0  object store + commit DAG
    └── PR 2  vcs/m1-block-manifests      M1  immutable Merkle block map
        └── PR 3  vcs/m2-checkpoint-archive  M2a checkpoint bridge
            └── PR 4  vcs/m2b-historical-reads  M2b native read-only path
                └── PR 5  vcs/m2b-copy-on-write M2c durable writable path
                    └── M3 vcs/m3-local-version-control    (planned)
                        ├── M4 vcs/m4-merge                   (planned)
                        └── M5 vcs/m5-distributed-repositories (planned)
```

M4 and M5 can share M3's contract and develop as siblings only if work is truly
independent; otherwise implement sequentially to reduce branch maintenance.
Retarget the remaining sibling when its common ancestor merges. No additional
integration or test-only PR is required. PR #5 retains its existing branch name
for stack stability; M2c is its milestone designation.

## Resume here first

| PR / milestone | Last qualified status at snapshot | Remaining gate |
| --- | --- | --- |
| [#1 M0](https://github.com/laurajoyhutchins/duckdb/pull/1) | Standalone object/commit/ref tests, prefix recovery and deterministic IDs pass | Native integration and final durability review |
| [#2 M1](https://github.com/laurajoyhutchins/duckdb/pull/2) | Immutable map, reopen/diff, corruption and prefix recovery pass | Native integration and scaling review |
| [#3 M2a](https://github.com/laurajoyhutchins/duckdb/pull/3) | Native DuckDB 2.0.1 archive/restore oracle: 167,900 row comparisons | Keep native-format checks qualified against the fork |
| [#4 M2b](https://github.com/laurajoyhutchins/duckdb/pull/4) | CMake opt-in configured; adapter and test translation units compile | Link and execute `vcs_native_history_test` with the fork's engine |
| [#5 M2c](https://github.com/laurajoyhutchins/duckdb/pull/5) | COW test suite, 160 randomized mutations, crash-prefix samples, scratch I/O fault, independent 55,400 restored row comparisons pass | Native writable filesystem, durable working state/WAL, explicit VCS publication and restart recovery |

Last implementation heads at this snapshot (the roadmap commit advances #5):

- #4 `3cc3a01607479ab5da9a48e9d9742e1091214387`
- #5 `3b3501a6ad26605b0b0ee4eef18ff4a69c9b6908`

The full native engine was still compiling in a separate checkout when this
roadmap was written. No successful native runtime qualification is asserted.
The independent 2.0.1 Python-wheel oracles test archive/overlay compatibility
by restoration, not native mount or writable-engine integration. ASan/UBSan
passed on the overlay with leak detection disabled because LSan could not run
under the previous execution sandbox; leak qualification remains open.

### Reproducible setup and commands

On Linux, use a C++17-capable compiler, CMake, Ninja, make, pkg-config and
OpenSSL development headers. The previous workspace used GCC 14.2, CMake
4.5.2, Ninja 1.13.2 and OpenSSL 3.5.10. They are recorded as a reproducible
reference, not newly imposed minimum versions. The Python fixture oracles
need an independently supplied DuckDB 2.x wheel; the verified one was 2.0.1.

1. Fetch and inspect the actual PR heads before starting work (they may have
   advanced since this snapshot). If a build session already exists, inspect
   its logs and reuse its outputs; never configure a build directory while
   another process is actively using it.
2. Use PR #4's branch for read-path qualification and fixes. When its native
   test passes, propagate fixes to PR #5. A separate worktree can be used for
   development while the engine compiles; do not create a new feature branch
   for each test or fix.
3. Run the standalone suite at the branch under test:

   ```sh
   make -C tools/versioned_storage test
   # With the independent DuckDB Python wheel on PYTHONPATH:
   make -C tools/versioned_storage test-native
   # On PR #5 or descendants only:
   make -C tools/versioned_storage test-overlay-native
   ```

4. When the existing build is no longer active, configure the native test in
   the same build directory to reuse compiled objects where possible:

   ```sh
   cmake -S . -B build/reldebug -G Ninja \
     -DCMAKE_BUILD_TYPE=RelWithDebInfo -DDUCKDB_VCS_EXPERIMENTAL=ON
   cmake --build build/reldebug --target vcs_native_history_test -j3
   ctest --test-dir build/reldebug -R '^vcs_native_history_test$' --output-on-failure
   ```

   Follow `AGENTS.md` for upstream `make reldebug`, `build/reldebug/test/unittest`
   and targeted sqllogictests. Record toolchain, commit SHA, commands, test
   counts, failures and logs in the owning PR. Run the appropriate upstream
   suites before marking native milestones ready; standalone tests alone are
   insufficient.
5. Resume M2c at the *first unchecked gate* below. Do not advance M3's SQL
   write interface ahead of a qualified, durable M2c working copy.

### Previous local workspace (optional, not required to resume)

The compilation checkout was `duckdb-checkout/` on #4. The separate worktree
`duckdb-next/` on #5 contained the overlay. The local shell environment was
`duckdb-build-env.sh`; `m2-build-deps/` and `m2-runtime/` provided CMake/Ninja
and the independent wheel. `duckdb-m2b-native-build.log` was the live compile
log; `duckdb-m2cow-test-final.log`, `duckdb-m2cow-native-final.log`,
`duckdb-m2cow-resolve-green.log`, and `duckdb-m2cow-sanitized-rerun.log` recorded
qualification. These are workspace-local, not tracked dependencies; a fresh
checkout can recreate the tests using the commands above. Do not assume any
old compiler process, shell session, artifacts or logs survived a new chat.

## M0 / M1 / M2a: inherited gates (PRs #1–#3)

- [x] Typed content-derived identifiers; append-only durable objects and CAS refs.
- [x] Immutable Merkle manifests with sparse block IDs and disk-backed payloads.
- [x] Typed native checkpoint descriptor, byte-preserving capture/restore,
      independent SQL/index/catalog parity, WAL-sidecar exclusion.
- [ ] Revalidate inherited tests after each ancestor change, including crash
      prefix and corruption fixtures; follow native-format changes explicitly.
- [ ] Qualify real injected I/O failures and process crash/reopen, not just
      synthetic truncated byte prefixes; document filesystem assumptions.
- [ ] Review scaling (index memory, per-object fsync, sparse Merkle traversal,
      archive open scan) and benchmark on representative analytical data.

Keep fixes in their owning PRs. Do not add production claims for the
experimental archive format or imply arbitrary power-loss durability.

## M2b: native historical reads (PR #4)

- [x] Explicit host-selected archive; immutable commit URI namespace.
- [x] Shared read-only locks; no implicit archive creation/repair; reject mutation.
- [x] Native filesystem/handle code and end-to-end test compile.
- [ ] Complete the native library and run `vcs_native_history_test` at the exact
      #4 head. Fix actual runtime issues on #4, not a child branch.
- [ ] Qualify 16 KiB and 256 KiB allocation sizes, concurrent positioned reads,
      cross-header and block reads, EOF/bounds, closed handles, invalid/opaque
      commit, no WAL or restored database, old/new schema and point lookup,
      cross-revision join and read-write attach rejection.
- [ ] Exercise external-file access policy, namespace/path isolation, failure
      translation and corrupted archive behavior using the real engine.
- [ ] Upstream storage, attach, catalog and file system regression tests; retain
      existing file formats and default builds.

Exit: direct read-only SQL from the archive through the normal
`SingleFileBlockManager` with no reconstructed database, native query parity,
and no archive mutation. This milestone is not satisfied by the wheel oracle.

## M2c: writable working copy and publication (PR #5)

### Already implemented

- [x] `CheckpointOverlay` tracks header writes, dirty blocks, sparse zero-fill,
      truncation and reusable scratch slots over a typed parent commit.
- [x] `Seal()` validates native header geometry and builds an immutable descriptor
      while reusing unchanged block identities. `Publish()` compares branch head,
      creates a commit with the base as parent, then CAS-publishes the ref.
- [x] Ephemeral disk spool prevents intermediate writes from polluting the archive;
      injected partial scratch I/O failure poisons the working copy, with no ref
      mutation. No durable native working state is implied.
- [x] CLI `resolve` pins the branch to an immutable commit URI. Read operations
      use read-only locks. Independent exact byte/descriptor/SQL oracle passes.

### Implementation queue (all commits in #5)

- [ ] Propagate #4 runtime fixes; agree on a single writer/exclusive checkout
      contract for the first native write implementation. Preserve immutable
      historical revisions. Do not widen multi-writer scope yet.
- [ ] Define durable working generation: base commit, expected branch head,
      working checkpoint descriptor/epoch, native header iteration and WAL
      identity, with explicit recovery state. Working checkpoint is not a VCS
      commit. Specify metadata encoding, migration, and lock ownership before
      writing code; prototype state machine and crash-prefix tests first.
- [ ] Introduce a durable dirty-block/spool or generation journal with checksums,
      recovery and directory/file sync ordering. The present ephemeral `tmpfile`
      overlay cannot satisfy native `Sync()`; a process crash loses it by design.
- [ ] Implement opt-in writable file handle mapping for `DatabaseHandle`
      positional write, size/truncate, flush/sync and conservative trim semantics;
      bind all companion WAL paths to the same working generation. Prevent
      fallback to arbitrary host paths or immutable commit URI writes.
- [ ] Integrate explicit native ordering, using the existing engine's transaction
      manager; preserve `WALStartCheckpoint`, pre-header sync, alternate header
      write + sync, and `WALFinishCheckpoint`. Track native checkpoint completion
      separately from user VCS publication. Never discard required WAL based on
      an unpersisted scratch image.
- [ ] Design restart/replay: open a verified working root matching WAL epoch;
      recover torn generation publication; reconcile main/checkpoint/recovery WAL
      without silently dropping acknowledged SQL transactions. Keep a prior
      recoverable generation until the new one and WAL transition are durable.
- [ ] Implement explicit repository commit at a qualified quiescent boundary:
      drain durability under the correct commit lock, checkpoint safely, handle
      remaining WAL or reject if not quiescent, seal the working image, append
      commit, CAS branch ref, and durably reconcile working-generation metadata.
      SQL `COMMIT` and ordinary `CHECKPOINT` must not automatically move VCS refs.
- [ ] Handle branch CAS failure, interrupted commit/ref publication and abandoned
      dirty workspace without exposing a partial revision. Explicitly specify
      whether uncommitted acknowledged SQL data remains recoverable on restart.
- [ ] Native tests: create/open working copy from a committed revision, DML/DDL,
      transactions COMMIT/ROLLBACK, checkpoint, explicit VCS publication, reopen,
      read earlier revision, compare against native local-file oracle, branch/CAS
      conflicts, crash/fault injection at every durability transition. Add WAL
      recovery tests including secondary WAL and injected sync failures.
- [ ] Security/robustness: path namespace isolation, permission failures, size and
      resource limits, lock hygiene, safe cleanup; storage/WAL/upstream regressions
      and benchmark with representative analytical database sizes.

### Source map and ordering invariants

| Component | Starting point |
| --- | --- |
| Immutable store/ref CAS | `tools/versioned_storage/store.{hpp,cpp}` |
| Merkle block map | `tools/versioned_storage/block_manifest.{hpp,cpp}` |
| Native header extraction and byte ranges | `tools/versioned_storage/checkpoint_archive.{hpp,cpp}` |
| Read-only native adapter | `tools/versioned_storage/versioned_file_system.{hpp,cpp}` |
| Working image / explicit publication | `tools/versioned_storage/checkpoint_overlay.{hpp,cpp}` |
| Native file handle | `src/storage/database_handle.cpp` |
| Header write and data/header sync | `src/storage/single_file_block_manager.cpp`, `WriteHeader` |
| Checkpoint coordinator | `src/storage/checkpoint_manager.cpp` |
| WAL rotation and completion | `src/storage/storage_manager.cpp`, `WALStartCheckpoint`, `WALFinishCheckpoint` |
| WAL replay | `src/storage/wal_replay.cpp` |
| WAL record writer | `src/storage/write_ahead_log.cpp` |

Existing blocks/header sync ordering must survive overlay substitution. The
secondary WAL may contain commits not covered by the checkpoint; it cannot be
blindly discarded. If a complete crash-safe working-generation protocol is not
yet implemented, keep native write access disabled. Avoid a parallel SQL engine
or an incompatible file format. First choose and qualify the minimal
single-writer model, then consider reader/writer concurrency improvements.

Exit: native SQL writable working copy and explicit VCS commit with durable
restart/replay, immutable original revision, validated correct behavior at each
failure boundary, and no reconstructed full database. Runtime tests must use
the fork, not just an independent wheel. This is the predecessor gate for M3.

## M3 stub: local version control and logical diffs

**Proposed branch:** `vcs/m3-local-version-control`. Base: qualified M2c (#5)
or its merged successor. Open one implementation PR when started.

- [ ] Define repository/session identity, durable working-copy state, current
      branch vs pinned detached history. Document exact SQL versus VCS commit
      and staging semantics before freezing public names.
- [ ] Implement branch enumeration/create/delete, checkout/reset with dirty-state
      protections, status, staging and explicit version commit/log. Refuse silent
      loss of dirty or conflicted data; distinguish safe and forced operations.
- [ ] Stable catalog/table/column identity across branches, including rename and
      drop/recreate. Define supported persistent catalog objects and fallback/error
      policy; no physical block ID used as logical row identity.
- [ ] Historical query resolution and SQL-facing functions/table functions; pin
      a revision once, validate SQL access policy and avoid branch-head drift.
- [ ] Logical schema changes and deterministic row diffs for typed primary/composite
      keys and keyless multisets (including duplicates). Establish canonical value
      equality/order for NULL, NaN, collation, decimals, time zones, nested values;
      fail explicitly for unsupported cases. Do not conflate block diff with rows.
- [ ] Query scalability: exploit unchanged Merkle roots for skip opportunities
      without relying on physical ordering for semantic equivalence.
- [ ] Integration tests and documentation: local workflow, rename/schema changes,
      dirty reset/checkout refusal, keyless duplicates and typed data; compare the
      result against SQL oracle. Qualify default-build isolation and access policy.

Acceptance scenario: a user can initialize/open a repository, use normal SQL
DML/DDL, explicitly version-commit, make a branch, switch/revert a clean working
copy, view history/status, query pinned revisions and compare logical rows/schema.
All parent revisions remain immutable. Logical diff is independent of physical
block placement and keyless duplicates are not collapsed. No remotes or three-way
merge needed. Candidate names like `vcs_status`, `vcs_log`, `vcs_commit`, and
`vcs_diff` are proposals, not existing functions or promises of exact syntax.

## M4 stub: three-way relational merging

**Proposed branch:** `vcs/m4-merge`. Base: qualified M3.

- [ ] Commit graph merge-base selection including multiple merge bases, ancestry,
      fast-forward and no-op; deterministic results or explicit rejection.
- [ ] Three-way schema/catalog merge using stable identities; distinguish rename,
      incompatible type changes, drop/modify, conflicting constraints and indexes.
- [ ] Three-way row merge keyed by logical identity, not physical blocks; handle
      independent edits, conflicting edits, insert/insert and delete/update.
- [ ] Define conservative keyless multiset merge semantics and reject ambiguity
      rather than inventing row identity. Cover NULL/typed value comparison.
- [ ] Execute merge result using normal DuckDB transactions on a durable working
      copy, enforce all constraints, and materialize conflict records with base,
      ours, theirs and precise reasons. No partial published merged revision.
- [ ] Implement conflict status/resolution/abort/restart and explicit merge commit
      with ordered parents, fast-forward and stale-head protection; implement
      cherry-pick and revert in the same PR using the verified merge primitives.
- [ ] Tests: crisscross ancestry, add/delete/rename conflicts, disjoint changes,
      identical changes, keyless duplicates, unique/FK/check violations, merge
      failure rollback, interrupted resolution and publication recovery. Compare
      result with native SQL oracle and inspect parent graph.

Acceptance: independently modified branches can merge or expose unambiguous,
recoverable conflicts with explicit resolution. Source commits remain immutable;
constraints hold; no silent data loss or ref movement on failure. No remote
network transport is required to implement this milestone.

## M5 stub: distributed repositories and lifecycle

**Proposed branch:** `vcs/m5-distributed-repositories`. Base: qualified M3, or M4
if developing sequentially. Keep transport independent of the logical merge
implementation: divergent non-fast-forward push is rejected unless an explicit,
validated lease/force policy is requested. Do not require merge as a prerequisite
for transferring an immutable commit graph.

- [ ] Define versioned protocol and object inventory/discovery with capability
      negotiation, exact object hashes, dependencies, size limits, format version.
- [ ] Remote configuration, clone/fetch/push and remote-tracking refs; begin with
      local filesystem or in-process transport fixtures, then authenticated network
      transport. Keep credentials outside archive content, logs and commit metadata.
- [ ] Incremental Merkle/object transfer and deduplicated batch import; validate
      complete typed graph, checksums and reachable referenced objects before ref
      publication. Treat peer data as untrusted and bound resource usage.
- [ ] Atomic ref update with expected remote head, fast-forward checks and explicit
      force-with-lease behavior; interrupted transfer, retry and idempotence.
- [ ] Transport security/access policy, peer compatibility negotiation, malicious
      object/cycle/depth/size cases, integrity and authentication failure tests.
- [ ] Repository lifecycle: inventory, reachability including heads, remote refs,
      retained historical roots, working generations and in-flight transfers;
      define retention and dry-run GC, exclusive compaction/atomic replacement,
      crash recovery. Never collect a live reachable object or unqualified working
      generation. Keep destructive cleanup disabled until independently tested.
- [ ] Tests: two/three independent repositories, transfer of only missing objects,
      divergent push, stale lease, partial/corrupt transfer, repeated clone/fetch,
      retained history through compaction and interrupted cleanup. Test with large
      representative analytical data and record transfer/storage overhead.

Acceptance: independent repositories safely clone/fetch/push historical commits,
reuse existing objects, reject corrupt or unauthorized objects/refs, preserve
reachable history and recover from interrupted transfers. If GC is too large to
finish safely in this milestone, ship it disabled and retain its open checklist;
create a distinct later PR only when it warrants its own architectural review.

## Cross-cutting release gate (within milestone PRs, not another branch)

- [ ] Native build + relevant upstream regression suite, standalone, independent
      native-wheel oracles, native SQL integration and durability failure matrix.
- [ ] Determinism, type/identity semantics, immutable history, durable CAS,
      recoverable working state, archive integrity and security review.
- [ ] Benchmark archive open, point read, scans, small writes, checkpoint/diff,
      full and incremental transfer, and worst-case storage amplification.
- [ ] Document format evolution, platform support, limitations (Linux,
      unencrypted checkpoint prototype, buffered I/O), configuration and recovery.
- [ ] Explicitly distinguish experimental opt-in features from supported defaults.
      No production-readiness claim until all applicable gates pass.

Do not check an item simply because code compiles, an external-wheel restore
works or an earlier implementation exists. Update the milestone status with the
exact commit, executed command, result, evidence and remaining deficiencies.

### TDD: native writable acceptance target (#5)

`native_working_copy_test.cpp` is a deliberately RED contract with two
internal host entry points (`MakeWritableVersionedFileSystem` and
`PublishWorkingCopy`), declared in [working_copy.hpp](working_copy.hpp); production definitions do not exist yet.
See [contract/ARCHITECTURE.md](contract/ARCHITECTURE.md) for ownership and durability semantics. The source
syntax-checks against the fork. The full native link/run is blocked by the
ongoing engine build and missing implementation, not qualified. Implement the
actual entry points and explicit test-only durability callbacks; never
replace callbacks with simulated success. The read-only target remains
independent and default builds do not execute RED tests.

```sh
cmake -S . -B build/reldebug -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DDUCKDB_VCS_EXPERIMENTAL=ON -DDUCKDB_VCS_MVP_TESTS=ON
cmake --build build/reldebug --target vcs_native_working_copy_test -j3
ctest --test-dir build/reldebug -R '^vcs_native_working_' --output-on-failure
```

Four independent gates: concurrent secondary WAL rotation/replay, transactions (both allocation sizes), acknowledged
WAL recovery after process exit without destructor and with uncommitted data,
and real process exits after seven named durability transitions. Each crash
case requires the actual hook to fire, then reopens the working copy and
checks exact acknowledged row count/sum, immutable base and branch visibility.
These tests are the first-pass MVP minimum; later add native fsync error,
resource/policy, and upstream regression cases
as their implementation paths are developed. Do not weaken intentionally RED
assertions to compensate for missing implementation.
