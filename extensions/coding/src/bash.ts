export async function runBash(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const command = typeof args.command === "string" ? args.command : "";
  if (command.trim() === "") return { output: "Bash failed: command required", isError: true };
  let timeoutMs = 120000;
  if (typeof args.timeoutMs === "number" && Number.isFinite(args.timeoutMs) && args.timeoutMs > 0) {
    timeoutMs = Math.floor(args.timeoutMs);
  }
  if (timeoutMs > 600000) timeoutMs = 600000;
  const effect = await ctx.effect(
    "process.exec",
    { command, timeoutMs },
    { class: "atMostOnce" },
  );
  if (!effect || !effect.ok) {
    return { output: `Bash failed: ${effect && !effect.ok ? effect.error : "effect error"}`, isError: true };
  }
  const value = (effect.value && typeof effect.value === "object"
    ? (effect.value as Record<string, unknown>)
    : {}) as Record<string, unknown>;
  const stdout = typeof value.stdout === "string" ? value.stdout : "";
  const stderr = typeof value.stderr === "string" ? value.stderr : "";
  const exitCode = typeof value.exitCode === "number" ? value.exitCode : -1;
  const timedOut = value.timedOut === true;
  let output = stdout;
  if (stderr !== "") output += (output !== "" ? "\n" : "") + stderr;
  output += (output !== "" ? "\n" : "") + `[exit code: ${exitCode}]`;
  if (timedOut) output += "\n[timed out]";
  return { output, isError: exitCode !== 0 || timedOut };
}
