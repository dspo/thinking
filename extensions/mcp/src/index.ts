// MCP 扩展：配置发现与 stdio/HTTP 传输由 Host 发现会话配置并注入 `mcp-dynamic` 工具；
// 本扩展保留协议/命名辅助与内建注册条目。
export { encodeJsonRpcNotification, encodeJsonRpcRequest, parseJsonRpcLine, rpcErrorMessage } from "./client_stdio.ts";
export { buildMcpHttpRequest, parseMcpHttpResponse } from "./client_http.ts";

export function mcpToolName(server: string, tool: string): string {
  return `${server}__${tool}`;
}

export function normalizeMcpInputSchema(schema: unknown): Record<string, unknown> {
  if (schema && typeof schema === "object" && !Array.isArray(schema)) {
    return schema as Record<string, unknown>;
  }
  return { type: "object", properties: {} };
}

export default defineExtension({
  name: "mcp",
  version: "0.1.0",
  descriptions: { summary: "Minimal MCP client integration (dynamic tools discovered per session)." },
});
