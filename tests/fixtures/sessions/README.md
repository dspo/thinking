# sessions fixtures

Read-only, deterministic v1 session fixtures for export/read-view/resume tests.

## `basic/`

- Created by `thinking_cli new --cwd /tmp --title "Fixture Session" --model mock-model --provider mock`.
- `header.json`: `format: 1`, fixed sessionId `01a2a455-626b-7be5-9348-3bcce1095da6`.
- `commits-000001.log`: seq 1 `meta` doc (`accessMode: full`, `approvalMode: auto`, `cwd: /tmp`,
  `writableRoots: ["/tmp"]`), seq 2 `agent` doc (`mock-model`, provider `mock`, effort `medium`) 的
  marker 行；`docs/history/meta.log` / `docs/history/agent.log` 为对应 rewindable 文档的 base+delta 记录。
- No snapshots, no lock file; open with `SessionStore::openReadOnly` or copy to temp before writable tests.
