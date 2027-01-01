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
