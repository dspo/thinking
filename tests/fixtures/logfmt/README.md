# logfmt fixtures

These are read-only, deterministic fixtures for `I7` (data as migration) tests.

## `v0/`

- `header.json`: `format: 0` (pre-v1 record dialect).
- `log-000001.seg`: two valid commit frames; seq 1 contains a legacy op
  `{"op":"legacy_doc","name":"meta","value":{"title":"v0 fixture"}}`;
  seq 2 contains a normal v1 `entry` op.
- `MigratorRegistry` maps `legacy_doc` -> `{"op":"doc","name":...,"v":1,"value":...}`
  in memory. Tests register the test-only `0 -> 1` migrator before opening and
  unregister it afterwards; files are never rewritten by the test or by a
  read-only open.
