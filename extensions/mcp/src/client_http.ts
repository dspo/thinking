// MCP HTTP JSON-RPC（POST；兼容 application/json 与 text/event-stream SSE 响应）。

export interface McpHttpRequest {
  url: string;
  headers: string[];
  body: string;
}

function headerList(headers: Record<string, string> | undefined): string[] {
  const out = ["content-type: application/json", "accept: application/json, text/event-stream"];
  if (headers) {
    for (const key of Object.keys(headers)) {
      const lower = key.toLowerCase();
      if (lower === "content-type" || lower === "accept") continue;
      out.push(`${key}: ${headers[key]}`);
    }
  }
  return out;
}

export function buildMcpHttpRequest(
  url: string,
  id: number,
  method: string,
  params: unknown,
  headers?: Record<string, string>,
): McpHttpRequest {
  return {
    url,
    headers: headerList(headers),
    body: JSON.stringify({ jsonrpc: "2.0", id, method, params: params ?? {} }),
  };
}

export interface ParsedJsonRpc {
  result?: unknown;
  error?: string;
}

function parseMessage(text: string, id: number): ParsedJsonRpc | null {
  let parsed: unknown;
  try {
    parsed = JSON.parse(text);
  } catch {
    return null;
  }
  if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) return null;
  const record = parsed as Record<string, unknown>;
  if (record.id !== id) return null;
  if (record.error !== undefined) {
    const err = record.error;
    const message = typeof err === "string"
      ? err
      : err && typeof err === "object" && typeof (err as { message?: unknown }).message === "string"
        ? (err as { message: string }).message
        : "mcp rpc error";
    return { error: message };
  }
  return { result: record.result };
}

export function parseMcpHttpResponse(body: string, id: number): ParsedJsonRpc | null {
  const direct = parseMessage(body, id);
  if (direct) return direct;
  for (const rawLine of body.split("\n")) {
    let line = rawLine.trim();
    if (!line.startsWith("data:")) continue;
    line = line.slice(5).trim();
    if (line === "" || line === "[DONE]") continue;
    const parsed = parseMessage(line, id);
    if (parsed) return parsed;
  }
  return null;
}
