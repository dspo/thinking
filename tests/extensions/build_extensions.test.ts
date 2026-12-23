import { describe, expect, test } from "bun:test";
import { createHash } from "node:crypto";
import { mkdtempSync, readFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { buildExtensionEntry } from "../../script/build-extensions.ts";

describe("build-extensions", () => {
  test("TS 样例扩展打包为单文件 IIFE 并计算 manifest sha256", async () => {
    const outDir = mkdtempSync(join(tmpdir(), "thinking-ext-build-"));
    try {
      const entry = await buildExtensionEntry(
        join(import.meta.dir, "..", "support", "extensions", "sample", "src", "index.ts"),
        outDir,
      );
      expect(entry.name).toBe("sample");
      expect(entry.version).toBe("1.0.0");
      expect(entry.file).toBe("sample-1.0.0.js");
      const code = readFileSync(join(outDir, entry.file), "utf8");
      const sha = createHash("sha256").update(code).digest("hex");
      expect(entry.sha256).toBe(sha);
      expect(code).toContain("defineExtension");
      expect(code).toContain("sample-task");
      expect(code).toContain("sample_echo");
    } finally {
      rmSync(outDir, { recursive: true, force: true });
    }
  });
});
