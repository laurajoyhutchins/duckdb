# MVP executable SQL contract (RED)

Run explicitly against the shared library built from this fork:

    VCS_DUCKDB_LIBRARY=/absolute/path/to/libduckdb.so python3 -m unittest discover -s tools/versioned_storage/mvp_tests -v

The C ABI harness opens real DuckDB connections and executes SQL. No mocked
repository, skipped missing SQL functions, wheel fallback, or expectedFailure.
A stock DuckDB must pass the engine smoke test and fail repository setup.
Tests are intentionally opt-in until implementation; change the default gate
to required once each milestone qualifies. Require all relevant tests to pass
against the actual fork before marking a milestone complete.

Experimental SQL contract v1 (see ../contract/LOCAL.md and ../contract/sql_m3.json; revise explicitly with tests):
* Init/open attaches one writable repository as `repo`, default branch main.
* `vcs_head()`, `vcs_status()`, `vcs_log()`, `vcs_parents(id)`,
  `vcs_branches()` expose structured state. Commit IDs are SHA-256 hex.
* `vcs_add(table|'.')` stages a table or all changes; `vcs_commit(message)`
  publishes staged state only. SQL COMMIT and CHECKPOINT never publish refs.
* Branch creation, checkout, clean reset and branch deletion are explicit calls.
  Dirty checkout/reset reject rather than silently discarding acknowledged data.
* `vcs_attach(ref, alias)` pins a read-only revision; ref movement does not
  change its subsequent reads. `vcs_diff(from,to,table)` emits one row per
  logical change with change_type and nullable JSON old_row/new_row. Keyless
  differences preserve multiplicity. `vcs_schema_diff(from,to)` reports object
  identity and old/new names, including a rename rather than drop/create.
* Errors must identify the actual rejection reason; a missing function is not
  an acceptable negative result.

This is an acceptance boundary, not an implementation prescription. Add
engine unit tests for individual algorithms and the canonical typed-value
matrix as implementation decisions become concrete. Do not loosen the tests
to make incomplete features look green.

## Typed-value qualification

`test_typed_values.py` generates one independent repository test per core
SQL type/edge case. The oracle uses native SQL typed `IS DISTINCT FROM`,
not string equality. Each case checks unchanged, changed, value-to-NULL,
NULL-to-value and NULL-to-NULL rows, both native historical snapshots, and
the lossless typed projection of diff payloads. Explicit tests additionally
cover composite key boundaries, collations, nested NULL versus empty,
and JSON null versus SQL NULL. The separate oracle smoke test executes all
input DDL/DML without any VCS function.

For JSON payloads use lossless encodings (e.g. exact integer/decimal digits,
non-finite values and binary bytes), preserve SQL types and distinguish SQL
NULL from JSON null. Never silently stringify values to compute equality.
Extension-defined custom types are not covered by this core matrix; reject
unsupported semantics explicitly, and add type-specific tests before enabling.

## Contract checks

Run `python3 -m unittest discover -s tools/versioned_storage/mvp_tests -p test_contract_spec.py -v`
with VCS_DUCKDB_LIBRARY set for per-function native registration checks. These
checks query duckdb_functions() directly, so each missing or wrong SQL
registration is independently RED instead of being masked by missing init.
To validate metadata/service/test coverage without a native runtime, run
`cd tools/versioned_storage/mvp_tests && python3 -m unittest test_contract_spec.ContractSpec -v`.
