# M5 RED contract (independent of M4)

Run test_remotes.py with unittest discovery and the fork library (see README).
Local archive transport is the initial MVP: separate actual repositories,
not two aliases pointing to the same store. Repository paths refer to the
existing append-only archive file; working state is managed by the engine.

* vcs_clone(source,destination) attaches destination as repo and configures
  origin plus origin/main. vcs_remote_add(name,path) adds a local peer.
* vcs_fetch(name) imports validated immutable objects and updates tracking
  refs only. vcs_fetch_stats() reports newly imported objects and payload
  bytes, both zero for a repeated fetch of unchanged heads.
* vcs_refs() exposes name, commit_id; tracking refs can be pinned with
  vcs_attach. vcs_fast_forward(ref) only succeeds for a descendant or no-op.
* vcs_push(remote,branch,expected_remote_head) must accept only a verified
  fast-forward with a matching lease. No implicit force, no merge required.
* Corrupt or missing peer data must fail with a meaningful diagnostic and
  leave all previous refs intact; a clean retry succeeds.

These cover first-pass local transport. Add object-level missing-dependency,
hash mismatch, depth/size limits, mid-transfer fault injection, and exact
incremental inventory assertions to transport unit tests when the protocol
exists. Authenticated network transport and destructive GC/compaction are
not implied to be implemented; keep them disabled until their own acceptance
and crash-recovery cases pass. Preserve all reachable history in the MVP.

## Additional security and lifecycle acceptance

Run `test_malicious_transfer.py` against the real fork: checksummed
malformed archive records exercise dependency, type, length, checksum,
truncation, parent-count, ref, and path-validation failures. The remote has
a legitimate newer commit before the injected bad frame; **no** tracking ref
may advance until the complete transfer is verified. A clean retry must work.

Run `test_network.py` against the built fork and a genuine native server:

    VCS_DUCKDB_LIBRARY=/absolute/path/to/libduckdb.so \
    VCS_DUCKDB_SERVER=/absolute/path/to/duckdb-vcs-server \
    python3 -m unittest discover -s tools/versioned_storage/mvp_tests -p test_network.py -v

The server executable and its CLI are proposed test contract, not implemented.
It binds loopback on port 0, writes the actual port as JSON to --ready-file,
uses TLS certificate/key files and a private JSON --auth-file of scoped tokens.
Client vcs_remote_auth(remote,ca_file,token_file) references credentials outside
repository storage. The fixture generates its own CA, signed localhost
certificate, unrelated CA and random scoped tokens using OpenSSL; verifies
trust and hostname, missing/invalid credentials, read versus write authorization,
non-disclosure, valid fetch, push and repeat-fetch deduplication.

Test-enabled servers additionally accept --test-fault and --test-events-file.
The eight named faults must alter the actual serialized transfer or interrupt
the actual live stream, and append a JSON event containing fault and
stage="sent" only when emitted. These hooks must be excluded from production
builds; no fake endpoint, unconditional errors or trace-only simulation.
Cycle tests permit hash rejection because an internally consistent SHA-256
cycle is not a practical fixture. Scope the server to its archive and reject
untrusted dependency graphs before any ref publication.

`test_gc.py` defines the proposed inventory and lifecycle contract:
vcs_objects() (object_id,object_type,size_bytes), vcs_gc_plan()
(object_id,reachable,reason) with every object accounted for,
vcs_gc('dry-run'|'compact'), persistent vcs_pin/vcs_unpin(commit).
Dry-run is byte-preserving. Compaction must preserve every reachable hash,
and reclaim exactly the planned garbage. Live historical readers, staged
and dirty working generations must survive, or compaction must reject as
busy without mutation. Remote tracking roots count. The subprocess crash
matrix uses test-build-only vcs_test_fault('gc',phase,'exit86') to bypass
destructors after actual named storage transitions; return code 86 is
mandatory and a retry must preserve all live history. These are proposed
internal interfaces; never enable destructive GC before all tests pass.

In-flight GC qualification uses the real server test hook
`pause-transfer-after-inventory`: after pinning the negotiated object snapshot
the server emits stage="paused" and waits for --test-release-file. While
the transfer is blocked the test tries to reset/compact the source from
an independent writer. Exclusive locking or a busy response is acceptable;
otherwise the negotiated commit must still exist and the actual fetch must
finish successfully with the same hash and rows.

The shared declaration and exact SQL signatures are now in
../remote_contract.hpp, ../contract/REMOTES.md and ../contract/sql_m5.json.
Run the inherited `make -C tools/versioned_storage test-contract` gate.
Network framing and on-disk compaction format still require qualified design;
the ledger freezes semantic boundaries, not a claim that transport exists.
