# M5 transport, authentication and lifecycle contract

Owner: PR #8, sibling of M4. Depends only on M3. The internal
[remote_contract.hpp](../remote_contract.hpp) and machine-readable
[sql_m5.json](sql_m5.json) extend the same caller-bound RepositoryPublication
and VersionedRepository. Thirteen public experimental functions and one
test-only registration are owned here.

## Transport and refs

* Clone constructs an independent destination repository, attaches it as
  repo, records origin and origin/main, and returns its checked-out commit.
  Failure may not replace a pre-existing destination or expose a partial
  published graph. Local paths are regular archive files; network endpoints
  use authenticated TLS. Treat peer names, URIs and all peer bytes as untrusted.
* ObjectEnvelope carries a declared typed SHA-256 ID and the canonical Store
  payload. Actual transport frame decoding must check declaration/length and
  resource limits before allocating. Verify canonical hash, kind, dependency
  type and complete graph closure; reject missing dependencies, wrong depths,
  duplicate IDs with differing bytes, cycles, incompatible formats and
  oversized or truncated frames. Existing Store maximum record payload is
  64 MiB; negotiate object, total-byte, object-count and depth limits bounded
  by local policy. Do not accept a peer's claimed limits unconditionally.
* Negotiate compatible protocol/format versions, pin a consistent ref snapshot
  and request only missing IDs. Identical IDs reuse existing objects.
  ObjectReadStream holds the graph pin until complete/destroyed; a broken
  stream is not successful EOF. ObjectWriteStream stages verified objects and
  publishes refs only after validated closure, authentication and all expected
  leases. Unreachable staged immutable objects may be left for safe GC, not
  partially published refs. The same semantic interface serves local and TLS
  transport. A byte-level network wire format is deliberately not frozen here;
  specify frame encodings and negotiation before implementing the server.
* Fetch atomically updates tracking refs, not HEAD or working state.
  LastFetchStats counts newly imported unique objects and canonical payload
  bytes only, not protocol overhead. An unchanged repeat fetch returns 0,0.
  Push requires exact expected remote head and a descendant (or identical)
  target. No implicit force or merge; dirty fast-forward rejects. A stale lease
  or divergent ref fails without mutation. Ref edits use M3's atomic
  CompareExchangeRefs boundary and validated names; remote refs cannot be
  materialized as file paths.
* Refs lists local/tracking names and commit IDs. The immutable pin used by
  historical attachments may target either. Authentication state is external
  to the archive/commit graph and diagnostics; never store tokens in repo files,
  URLs, SQL results, commit data or logs. Empty token-file reference is an
  unauthenticated attempt, not authorization. Verify trusted CA chain,
  expiry and endpoint hostname; use scoped read versus read-write tokens.

## Server executable contract

`VCS_DUCKDB_SERVER` names the genuine future server executable. Test fixture
CLI (the server is not implemented):

    duckdb-vcs-server --archive PATH --listen HOST:PORT \
      --tls-cert CERT --tls-key KEY --auth-file AUTH --ready-file READY

Port 0 selects an available port; READY is JSON with actual numeric port and
is written only when listening with TLS enabled. AUTH is private JSON
`{"tokens":[{"token":"...","scope":"read"},{"token":"...","scope":"read-write"}]}`.
Readiness/log files never include secrets. Shut down cooperatively; no implicit
public binding in tests (loopback only).

Only a separately compiled test server accepts --test-fault,
--test-events-file and --test-release-file. Named emitted-transfer faults:
wrong-object-hash, missing-dependency, conflicting-duplicate-object,
cyclic-dependency, excessive-graph-depth, oversized-declared-length,
incompatible-protocol, disconnect-mid-object. Write a JSONL event
`{"fault":"NAME","stage":"sent"}` only after the actual modified frame or
partial stream is emitted. pause-transfer-after-inventory writes stage
"paused" only after pinning the real negotiated graph, then waits for the
release-file signal. Production has no such surface.

## Reachability and compaction

* Objects lists every immutable object exactly once, with canonical typed
  payload size (not frame overhead); kinds are chunk/manifest/checkpoint/commit.
  GcPlan has one entry per inventory ID and nonempty reason for either
  reachable or unreachable (follow transitive typed dependencies).
* Root set includes local refs, tracking refs, durable explicit pins, active
  historical readers, every acknowledged/staged working generation, pending
  operations, and negotiated in-flight transfers. If a safe consistent snapshot
  or exclusive maintenance lease cannot be acquired, reject as busy. Never
  silently discard or pretend unreachable.
* Collect(dry-run) is byte-preserving and returns zero reclaimed objects/bytes.
  Collect(compact) reclaims exactly unmarked objects under a revalidated plan,
  preserving all reachable IDs and working/staged state; result counts objects
  and canonical payload bytes removed. Persist pin/unpin through reopen; unpin
  does not override another live root.
* Current Store uses an inode advisory lock. Replacing an archive under only
  that lock would allow a new writer to lock a different inode. Before
  compaction, introduce a stable maintenance/repository lock identity shared
  by all opens/leases across replacement, and qualify lock order, readers,
  symlink/path handling and crash recovery. Copy reachable objects with verified
  hashes to exclusive candidate, fsync candidate, atomically replace, fsync
  parent directory, recover interrupted intent and verify refs/workspace.
  Do not enable destructive compact until the native tests pass.

Only DUCKDB_VCS_FAULT_INJECTION builds may register vcs_test_fault; it arms a
specific real GC phase with action exit86. Phases correspond to copying,
candidate-synced, before-replace, after-replace and directory-synced. Callback
terminates process immediately after actual phase; hooks are absent in
production. A normal return cannot satisfy the crash tests.
