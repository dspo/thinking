import { runTuiFromArgv } from "./main.tsx";

runTuiFromArgv(process.argv.slice(2)).catch((error: unknown) => {
  const message = error instanceof Error ? error.message : String(error);
  process.stderr.write(`thinking_tui: ${message}\n`);
  process.exitCode = 1;
});
