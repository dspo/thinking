import { homedir } from "node:os";
import { join, resolve } from "node:path";
import { createElement } from "react";
import { render } from "ink";
import { CapiClient, findThinkingLibrary } from "./ffi.ts";
import { App } from "./views/App.tsx";

export interface TuiCliOptions {
  sessionsRoot: string;
  lib?: string;
  model?: string;
  provider?: string;
  cwd: string;
  pollMs: number;
}

function defaultSessionsRoot(): string {
  const env = process.env.THINKING_SESSIONS_ROOT;
  if (env !== undefined && env !== "") return env;
  return join(homedir(), ".local", "share", "thinking", "sessions");
}

export function parseTuiArgs(argv: string[]): TuiCliOptions {
  const options: TuiCliOptions = {
    sessionsRoot: defaultSessionsRoot(),
    cwd: process.cwd(),
    pollMs: 33,
  };
  for (let index = 0; index < argv.length; index++) {
    const arg = argv[index];
    let flag = arg;
    let inlineValue: string | undefined;
    const eq = arg.indexOf("=");
    if (eq > 0) {
      flag = arg.slice(0, eq);
      inlineValue = arg.slice(eq + 1);
    }
    const value = (): string => {
      if (inlineValue !== undefined) return inlineValue;
      index += 1;
      return argv[index] ?? "";
    };
    if (flag === "--sessions-root") options.sessionsRoot = resolve(value());
    else if (flag === "--lib") options.lib = resolve(value());
    else if (flag === "--model") options.model = value();
    else if (flag === "--provider") options.provider = value();
    else if (flag === "--cwd") options.cwd = resolve(value());
    else if (flag === "--poll-ms") {
      const parsed = Number.parseInt(value(), 10);
      if (Number.isFinite(parsed) && parsed >= 16 && parsed <= 1000) options.pollMs = parsed;
    }
  }
  return options;
}

export async function runTui(options: TuiCliOptions): Promise<void> {
  const libPath = findThinkingLibrary(options.lib);
  if (libPath === null) {
    throw new Error("libthinking_c not found; build project or set --lib / THINKING_LIB");
  }
  const client = new CapiClient({ sessionsRoot: options.sessionsRoot }, libPath);
  const instance = render(
    createElement(App, {
      client,
      cwd: options.cwd,
      model: options.model,
      provider: options.provider,
      pollMs: options.pollMs,
    }),
  );
  try {
    await instance.waitUntilExit();
  } finally {
    client.close();
  }
}

export async function runTuiFromArgv(argv: string[]): Promise<void> {
  await runTui(parseTuiArgs(argv));
}
