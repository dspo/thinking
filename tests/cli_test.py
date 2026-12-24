#!/usr/bin/env python3
import json
import subprocess
import sys
import tempfile
from pathlib import Path

CLI = sys.argv[1]


def run(args, stdin=None, check=None):
    proc = subprocess.run([CLI] + args, input=stdin, text=True, capture_output=True)
    if check is not None:
        assert proc.returncode == check, f"exit {proc.returncode} != {check}: {proc.stderr}"
    return proc


with tempfile.TemporaryDirectory() as tmp:
    root = str(Path(tmp) / "sessions")
    global_args = ["--sessions-root", root]
    version = run(global_args + ["version"], check=0)
    assert version.stdout.strip() == "0.1.0", version.stdout

    created = run(global_args + ["new", "--cwd", tmp, "--title", "CLI Session"], check=0)
    session_id = created.stdout.strip()
    assert len(session_id) == 36 and session_id[14] == "7", session_id

    listed = run(global_args + ["list"], check=0)
    assert session_id in listed.stdout and "CLI Session" in listed.stdout, listed.stdout

    forked = run(global_args + ["fork", session_id], check=0)
    fork_id = forked.stdout.strip()
    assert len(fork_id) == 36 and fork_id != session_id, forked.stdout

    renamed = run(global_args + ["rename", fork_id, "Renamed", "Fork"], check=0)
    assert '"ok":true' in renamed.stdout, renamed.stdout
    listed_renamed = run(global_args + ["list"], check=0)
    assert fork_id in listed_renamed.stdout and "Renamed Fork" in listed_renamed.stdout, listed_renamed.stdout

    archived = run(global_args + ["archive", fork_id], check=0)
    assert '"ok":true' in archived.stdout, archived.stdout
    listed_after_archive = run(global_args + ["list"], check=0)
    assert fork_id not in listed_after_archive.stdout, listed_after_archive.stdout
    listed_all = run(global_args + ["list", "--all"], check=0)
    assert fork_id in listed_all.stdout, listed_all.stdout

    shown = run(global_args + ["show", session_id, "--json"], check=0)
    show_json = json.loads(shown.stdout)
    assert show_json["sessionId"] == session_id and show_json["seq"] == 1, show_json

    folded = run(global_args + ["fold", session_id], check=0)
    fold_json = json.loads(folded.stdout)
    assert fold_json["seq"] == 1 and "meta" in fold_json["docs"], fold_json

    viewed = run(global_args + ["view", session_id, "--json"], check=0)
    view_json = json.loads(viewed.stdout)
    assert view_json["viewId"].startswith("view-") and isinstance(view_json["entries"], list)
    assert "docs" in view_json and "tasks" in view_json and "wake" in view_json

    exported = run(global_args + ["export", session_id, "--format", "markdown"], check=0)
    export_json = json.loads(exported.stdout)
    assert "# CLI Session" in export_json["content"], exported.stdout

    out_file = Path(tmp) / "export.md"
    exported_out = run(
        global_args + ["export", session_id, "--format", "markdown", "--out", str(out_file)],
        check=0,
    )
    assert str(out_file) in exported_out.stdout, exported_out.stdout
    assert out_file.exists() and "# CLI Session" in out_file.read_text(), out_file.read_text()

    exported_jsonl = run(global_args + ["export", session_id, "--format", "jsonl"], check=0)
    jsonl_content = json.loads(exported_jsonl.stdout)["content"]
    jsonl_lines = [json.loads(line) for line in jsonl_content.splitlines() if line.strip()]
    assert jsonl_lines[0]["v"] == 1 and jsonl_lines[0]["kind"] == "session", jsonl_lines[0]
    assert all(line["v"] == 1 and "kind" in line and "seq" in line for line in jsonl_lines)

    prompted = run(global_args + ["prompt", session_id, "hello"])
    assert prompted.returncode == 0 and '"queued":true' in prompted.stdout, prompted.stdout

    missing = run(global_args + ["show", "missing-session"], check=1)
    assert "not_found" in missing.stderr, missing.stderr
    unknown = run(global_args + ["bogus-command"], check=2)
    assert "unknown command" in unknown.stderr, unknown.stderr

    host_input = (
        json.dumps({"id": 1, "cmd": "listSessions"}) + "\n" +
        json.dumps({"id": 2, "cmd": "createSession", "cwd": "/tmp", "title": "Pipe"}) + "\n" +
        json.dumps({"id": 3, "cmd": "whatever"}) + "\n"
    )
    hosted = run(global_args + ["host"], stdin=host_input, check=0)
    records = [json.loads(line) for line in hosted.stdout.splitlines() if line.strip()]
    lines = [record for record in records if "id" in record]
    assert lines[0]["id"] == 1 and lines[0]["ok"] is True and "sessions" in lines[0]["result"]
    assert lines[1]["id"] == 2 and lines[1]["ok"] is True and "sessionId" in lines[1]["result"]
    assert lines[2]["id"] == 3 and lines[2]["ok"] is False and lines[2]["error"]["code"] == "unknown_command"
    print("cli_test: PASS")
