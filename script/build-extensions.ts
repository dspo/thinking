#!/usr/bin/env bun
// 打包扩展：esbuild 单文件 IIFE（es2023、platform neutral），注入 defineExtension 桥。
// 产物：extensions/dist/<name>-<version>.js + extensions/dist/manifest.json
import { createHash } from "node:crypto";
import { existsSync } from "node:fs";
import { mkdir, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { build, type Plugin } from "esbuild";
import { engineShimSource } from "./engine-shims.ts";

export interface ManifestEntry {
  name: string;
  version: string;
  sha256: string;
  file: string;
}

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const DEFINE_BANNER =
  "var defineExtension = (def) => (typeof globalThis.defineExtension === 'function' ? globalThis.defineExtension(def) : def);";

function sha256Hex(data: string): string {
  return createHash("sha256").update(data).digest("hex");
}

interface ExtensionDefinition {
  name: string;
  version: string;
  [key: string]: unknown;
}

function validateDefinition(def: unknown): ExtensionDefinition {
  if (typeof def !== "object" || def === null) throw new Error("bundle did not define an extension");
  const record = def as Record<string, unknown>;
  if (typeof record.name !== "string" || !/^[a-z][a-z0-9-]*$/.test(record.name)) {
    throw new Error("invalid extension name");
  }
  if (typeof record.version !== "string" || !/^\d+\.\d+\.\d+$/.test(record.version)) {
    throw new Error("invalid extension version");
  }
  return def as ExtensionDefinition;
}

/** 打包单个扩展入口并返回 manifest 条目；写入 outDir。 */
const engineShimPlugin: Plugin = {
  name: "thinking-engine-shims",
  setup(pluginBuild) {
    pluginBuild.onResolve({ filter: /^engine:/ }, (args) => ({
      path: args.path,
      namespace: "thinking-engine",
    }));
    pluginBuild.onLoad({ filter: /.*/, namespace: "thinking-engine" }, (args) => {
      const source = engineShimSource(args.path);
      if (source === null) return { errors: [{ text: `unsupported engine module: ${args.path}` }] };
      return { contents: source, loader: "js" };
    });
  },
};

export async function buildExtensionEntry(entryPath: string, outDir: string): Promise<ManifestEntry> {
  const resolvedEntry = resolve(entryPath);
  const result = await build({
    entryPoints: [resolvedEntry],
    bundle: true,
    write: false,
    format: "iife",
    globalName: "__thinkingExtension",
    platform: "neutral",
    target: "es2023",
    legalComments: "none",
    logLevel: "silent",
    banner: { js: DEFINE_BANNER },
    plugins: [engineShimPlugin],
  });
  const output = result.outputFiles[0];
  if (output === undefined) throw new Error(`no output for ${entryPath}`);
  const code = output.text;
  let captured: unknown;
  const globalRecord = globalThis as Record<string, unknown>;
  const previous = globalRecord.defineExtension;
  globalRecord.defineExtension = (def: unknown) => {
    captured = def;
    return def;
  };
  try {
    // 在隔离函数里执行打包结果以读取定义元数据（不触网/不访问宿主）。
    const evaluate = new Function("globalThis", `${code}\n;return typeof __thinkingExtension !== "undefined" ? __thinkingExtension : undefined;`);
    const exported = evaluate.call(globalRecord, globalRecord) as { default?: unknown } | undefined;
    if (captured === undefined && exported !== undefined && exported !== null) captured = exported.default;
  } finally {
    if (previous === undefined) delete globalRecord.defineExtension;
    else globalRecord.defineExtension = previous;
  }
  const def = validateDefinition(captured);
  const fileName = `${def.name}-${def.version}.js`;
  await mkdir(resolve(outDir), { recursive: true });
  await writeFile(join(resolve(outDir), fileName), code, "utf8");
  return {
    name: def.name,
    version: def.version,
    sha256: sha256Hex(code),
    file: fileName,
  };
}

/** 按 builtin.json 顺序构建已存在的扩展目录并写 manifest。返回完整 manifest。 */
export async function buildBuiltinExtensions(
  root = ROOT,
  outDir = join(root, "extensions", "dist"),
): Promise<ManifestEntry[]> {
  const builtinList = JSON.parse(
    await readFile(join(root, "extensions", "builtin.json"), "utf8"),
  ) as unknown;
  if (!Array.isArray(builtinList)) throw new Error("extensions/builtin.json must be an array");
  const entries: ManifestEntry[] = [];
  for (const item of builtinList) {
    if (typeof item !== "string") throw new Error("builtin extension name must be string");
    let entry = join(root, "extensions", item, "src", "index.ts");
    if (!existsSync(entry) && item === "providers-opencode") {
      entry = join(root, "extensions", "providers", "opencode", "index.ts");
    }
    if (!existsSync(entry)) continue;
    entries.push(await buildExtensionEntry(entry, outDir));
  }
  await mkdir(outDir, { recursive: true });
  await writeFile(join(outDir, "manifest.json"), `${JSON.stringify(entries, null, 2)}\n`, "utf8");
  return entries;
}

if (import.meta.main) {
  const entries = await buildBuiltinExtensions();
  process.stdout.write(`built ${entries.length} extension bundle(s)\n`);
}
