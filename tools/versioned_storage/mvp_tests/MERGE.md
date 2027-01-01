# M4 RED contract

Run test_merge.py with unittest discovery and the fork library (see README).
A divergent merge prepares a durable working result, does not move HEAD, and
requires explicit vcs_commit after resolution. A fast-forward moves the ref
atomically; an ancestor merge is a no-op. Merge commit parent order is ours,
theirs. Conflicts survive reopen; vcs_conflicts exposes table_name, JSON key,
kind, and nullable JSON base_row/our_row/their_row. vcs_resolve(table,key,side)
accepts ours/theirs; vcs_merge_abort restores the pre-merge clean workspace.
Cherry-pick and revert publish new single-parent commits on success.

The tests exercise relational rather than physical merging, constraint
protection, schema identity, parent history, dirty refusal and recovery. Add
unit-level graph tests for multiple merge bases, keyless multi-set ambiguity,
composite typed keys, all remaining constraints and crash-boundaries as the
implementation is decomposed. No implementation should publish invalid data.

## Complex ancestry and merge ambiguity

`test_merge_ancestry.py` builds genuine commit DAGs via SQL, with merges
forming diamonds and crisscross histories. `vcs_merge_bases(left,right)`
must return all maximal common ancestors (not a timestamp or first-parent
heuristic); the result is symmetric. Multi-base merge may conservatively
reject ambiguity with a clean unchanged workspace, or perform a correct
recursive-base merge. The test accepts neither a random base nor silent
history loss. Second-parent ancestry is eligible for fast-forward.
Keyless overlapping duplicate removal must be materialized as a conflict or
rejected until an explicit, qualified multiset policy exists.

The shared declaration and exact SQL signatures are now in
../merge_contract.hpp, ../contract/MERGE.md and ../contract/sql_m4.json.
Run the inherited `make -C tools/versioned_storage test-contract` gate.
