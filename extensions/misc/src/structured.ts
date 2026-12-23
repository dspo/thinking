// structured-output：response_format/json_schema 规格化与工具 outputSchema 透传。

function asRecord(value: unknown): Record<string, unknown> | null {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : null;
}

export function extractStructuredContent(result: unknown): unknown | undefined {
  const record = asRecord(result);
  if (!record) return undefined;
  return Object.prototype.hasOwnProperty.call(record, "structuredContent")
    ? record.structuredContent
    : undefined;
}

export function normalizeResponseFormat(raw: unknown): Record<string, unknown> | null {
  if (raw === null || raw === undefined) return null;
  if (typeof raw === "string") {
    const trimmed = raw.trim();
    if (trimmed === "json_object") return { type: "json_object" };
    if (trimmed !== "") {
      return {
        type: "json_schema",
        json_schema: {
          name: "thinking_structured_output",
          schema: { type: "object", properties: {}, additionalProperties: true },
        },
      };
    }
    return null;
  }
  const record = asRecord(raw);
  if (!record) return null;
  if (record.type === "json_schema") {
    const nested = asRecord(record.json_schema);
    if (nested && typeof nested.name === "string" && nested.schema !== undefined) {
      const format: Record<string, unknown> = {
        type: "json_schema",
        json_schema: {
          name: nested.name,
          schema: nested.schema,
        },
      };
      if (nested.strict === true) {
        (format.json_schema as Record<string, unknown>).strict = true;
      }
      return format;
    }
  }
  if (record.type === "json_object") return { type: "json_object" };
  if (typeof record.name === "string" && record.schema !== undefined) {
    return {
      type: "json_schema",
      json_schema: { name: record.name, schema: record.schema },
    };
  }
  return {
    type: "json_schema",
    json_schema: { name: "thinking_structured_output", schema: record },
  };
}

export function responseFormatFromConfigAndTools(
  configFormat: unknown,
  tools: unknown[],
): Record<string, unknown> | null {
  const configured = normalizeResponseFormat(configFormat);
  if (configured) return configured;
  for (const raw of tools) {
    const tool = asRecord(raw);
    if (!tool) continue;
    const schema = tool.outputSchema;
    if (schema && typeof schema === "object") {
      const normalized = normalizeResponseFormat(schema);
      if (normalized) return normalized;
    }
  }
  return null;
}
