# Version-controlled DuckDB — experimental contract v1

Status: **interface specification, not implemented or released**. Acceptance
tests are the behavioral authority; change a signature and its tests together.
The version number identifies this development contract, not the on-disk
format, DuckDB storage version, network protocol or public stable ABI.

## Dependency direction and ownership

    M0 Store -> M1 BlockManifest -> M2a CheckpointArchive
       -> M2b read-only native filesystem -> M2c working_copy.hpp (#5)
          -> M3 repository_contract.hpp + SQL local contract (#6)
              -> M4 merge_contract.hpp + SQL merge contract (#7)
              -> M5 remote_contract.hpp + SQL transport/GC contract (#8)

Arrows are implementation dependency direction. M4 and M5 are siblings:
neither includes or requires the other's headers. After both qualify, integrate
them through the same repository/session core, not a duplicate SQL engine.
Keep the experimental native integration opt-in under DUCKDB_VCS_EXPERIMENTAL.
DUCKDB_VCS_MVP_TESTS controls test registration; fault handlers must additionally
be compiled into an explicit test build. Default DuckDB builds expose no VCS
SQL functions and do not change ordinary database file semantics.

## Native M2c boundary

`working_copy.hpp` is the sole declaration of the native writable factory,
publication entry points and durability hook types. The existing
`versioned_file_system.hpp` remains the immutable read-only factory.

* Mount one repository and one branch; its exclusively locked working
  generation owns main, secondary and recovery WAL namespaces. Never resolve
  archive URI components as arbitrary host file paths.
* A normal DuckDB SQL transaction commits/rolls back under native MVCC and WAL.
  Its acknowledged data must survive process death, but SQL COMMIT and
  CHECKPOINT do **not** advance a VCS ref.
* A native VCS publish requires a quiescent, validated checkpoint, durable
  working state and the expected branch head. Active SQL transactions or stale
  expected heads fail before exposing a new ref. Seal first, append commit,
  CAS ref, reconcile working generation. Durable intent/recovery must ensure
  consistent ref and workspace after any interruption. Do not drop acknowledged
  WAL records because a scratch checkpoint was constructed.
* Native history attaches a verified immutable commit ID; no ref re-resolution
  within a pinned historical read. Ordinary local DuckDB files are unaffected.
* SQL-facing code must use its caller's ClientContext. The Connection overload is
  an embedding/test convenience, not another transaction domain.
* The native factory and publisher are still undefined. No production bodies or
  fake-success stubs are added by this contract.

## Native fault phases

| Phase | Witness required |
| --- | --- |
| WAL_START | Real main-WAL checkpoint marker flushed, before checkpoint publication |
| WAL_ROTATED_UNLOCKED | Actual secondary WAL selected and commit lock released; concurrent writer can commit |
| BLOCKS_SYNCED | Native checkpoint data blocks persisted before header publication |
| HEADER_SYNCED | Native checkpoint header persisted |
| WORKING_GENERATION_SYNCED | Durable working-generation metadata updated |
| SECONDARY_WAL_RENAMED | Real secondary WAL promoted to main WAL |
| WAL_FINISHED | Native WAL checkpoint completion durable |
| COMMIT_SYNCED | Valid immutable commit durable, before ref publication |
| REF_SYNCED | Expected-head CAS durable |

These name actual transitions, not simulated progress. Emit only for operations
that reach them. The test callback can terminate the process or coordinate a
writer; do not hold a commit lock at WAL_ROTATED_UNLOCKED. Do not emit any
synthetic hook solely to satisfy a test. Nonempty test hooks are rejected outside
a fault-enabled build. Use existing engine locking order (commit lock before
transaction lock); namespace, generation and ref locks must not invert it.

## Contract changes and qualification

Each milestone contributes only its owned public surface and dependent tests.
Interface-only changes do not mark a feature implemented. Test code includes
the owning header instead of redeclaring it; downstream PRs inherit upstream
headers through the stack. Once implemented, tests must pass on the actual
fork and default-build isolation must be verified. Interface-only compile
checks and SQL metadata checks are useful independently but do not qualify
native runtime behavior.
