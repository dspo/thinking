// MCP stdio framing helpers（换行分隔 JSON-RPC；与实际 stdio 传输同语义）。

export interface JsonRpcResponse {
  jsonrpc?: string;
  id?: number | string | null;
  result?: unknown;
  error?: { code?: number; message?: string; data?: unknown } | string;
}

export function encodeJsonRpcRequest(id: number, method: string, params: unknown): string {
  return JSON.stringify({ jsonrpc: "2.0", id, method, params: params ?? {} }) + "\n";
}

export function encodeJsonRpcNotification(method: string, params: unknown): string {
  return JSON.stringify({ jsonrpc: "2.0", method, params: params ?? {} }) + "\n";
}

export function parseJsonRpcLine(line: string): JsonRpcResponse | null {
  const trimmed = line.trim();
  if (trimmed === "") return null;
  try {
    const parsed = JSON.parse(trimmed) as unknown;
    if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) return null;
    return parsed as JsonRpcResponse;
  } catch {
    return null;
  }
}

export function rpcErrorMessage(response: JsonRpcResponse): string {
  if (typeof response.error === "string") return response.error;
  if (response.error && typeof response.error === "object" &&
      typeof response.error.message === "string") {
    return response.error.message;
  }
  return "mcp rpc error";
}
