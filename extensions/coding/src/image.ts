const MIME_BY_EXT: Record<string, string> = {
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".jpeg": "image/jpeg",
  ".gif": "image/gif",
  ".webp": "image/webp",
};

const MAX_BASE64 = Math.floor(4.5 * 1024 * 1024);
const MAX_RAW = Math.floor((MAX_BASE64 * 3) / 4);
const MAX_DIMENSION = 2000;

const B64_TABLE = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

function decodeBase64Prefix(text: string, limit: number): Uint8Array {
  const out: number[] = [];
  for (let i = 0; i + 3 < text.length && out.length < limit; i += 4) {
    const a = B64_TABLE.indexOf(text[i]);
    const b = B64_TABLE.indexOf(text[i + 1]);
    const c = text[i + 2] === "=" ? -1 : B64_TABLE.indexOf(text[i + 2]);
    const d = text[i + 3] === "=" ? -1 : B64_TABLE.indexOf(text[i + 3]);
    if (a < 0 || b < 0) break;
    out.push((a << 2) | (b >> 4));
    if (c >= 0) out.push(((b & 15) << 4) | (c >> 2));
    if (c >= 0 && d >= 0) out.push(((c & 3) << 6) | d);
  }
  return new Uint8Array(out);
}

function u16be(bytes: Uint8Array, offset: number): number {
  return ((bytes[offset] ?? 0) << 8) | (bytes[offset + 1] ?? 0);
}
function u16le(bytes: Uint8Array, offset: number): number {
  return (bytes[offset] ?? 0) | ((bytes[offset + 1] ?? 0) << 8);
}
function u32be(bytes: Uint8Array, offset: number): number {
  return (((bytes[offset] ?? 0) << 24) | ((bytes[offset + 1] ?? 0) << 16) |
    ((bytes[offset + 2] ?? 0) << 8) | (bytes[offset + 3] ?? 0)) >>> 0;
}

function dimensions(bytes: Uint8Array, mime: string): { width: number; height: number } | null {
  if (mime === "image/png") {
    if (bytes.length < 24) return null;
    if (!(bytes[0] === 0x89 && bytes[1] === 0x50 && bytes[2] === 0x4e && bytes[3] === 0x47)) return null;
    return { width: u32be(bytes, 16), height: u32be(bytes, 20) };
  }
  if (mime === "image/gif") {
    if (bytes.length < 10) return null;
    const sig = String.fromCharCode(bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
    if (sig !== "GIF87a" && sig !== "GIF89a") return null;
    return { width: u16le(bytes, 6), height: u16le(bytes, 8) };
  }
  if (mime === "image/jpeg") {
    if (bytes.length < 4 || bytes[0] !== 0xff || bytes[1] !== 0xd8) return null;
    let offset = 2;
    while (offset + 3 < bytes.length) {
      if (bytes[offset] !== 0xff) {
        offset += 1;
        continue;
      }
      const marker = bytes[offset + 1];
      if (marker === 0xd8 || marker === 0xd9 || (marker >= 0xd0 && marker <= 0xd7)) {
        offset += 2;
        continue;
      }
      const length = u16be(bytes, offset + 2);
      if (length < 2) return null;
      if (marker >= 0xc0 && marker <= 0xcf && marker !== 0xc4 && marker !== 0xc8 && marker !== 0xcc) {
        if (offset + 9 >= bytes.length) return null;
        return { height: u16be(bytes, offset + 5), width: u16be(bytes, offset + 7) };
      }
      offset += 2 + length;
    }
    return null;
  }
  if (mime === "image/webp") {
    if (bytes.length < 30) return null;
    const riff = String.fromCharCode(bytes[0], bytes[1], bytes[2], bytes[3]);
    const webp = String.fromCharCode(bytes[8], bytes[9], bytes[10], bytes[11]);
    if (riff !== "RIFF" || webp !== "WEBP") return null;
    const chunk = String.fromCharCode(bytes[12], bytes[13], bytes[14], bytes[15]);
    if (chunk === "VP8X") {
      const width = 1 + ((bytes[24] ?? 0) | ((bytes[25] ?? 0) << 8) | ((bytes[26] ?? 0) << 16));
      const height = 1 + ((bytes[27] ?? 0) | ((bytes[28] ?? 0) << 8) | ((bytes[29] ?? 0) << 16));
      return { width, height };
    }
    if (chunk === "VP8 ") {
      if (bytes.length < 30) return null;
      return { width: u16le(bytes, 26) & 0x3fff, height: u16le(bytes, 28) & 0x3fff };
    }
    if (chunk === "VP8L") {
      if (bytes.length < 25) return null;
      const bits = (bytes[21] ?? 0) | ((bytes[22] ?? 0) << 8) | ((bytes[23] ?? 0) << 16) |
        ((bytes[24] ?? 0) << 24);
      return { width: (bits & 0x3fff) + 1, height: ((bits >> 14) & 0x3fff) + 1 };
    }
    return null;
  }
  return null;
}

export async function readImage(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const path = typeof args.path === "string" ? args.path : "";
  if (path === "") return { output: "read-image failed: path required", isError: true };
  const dot = path.lastIndexOf(".");
  const ext = dot >= 0 ? path.slice(dot).toLowerCase() : "";
  const mime = MIME_BY_EXT[ext];
  if (mime === undefined) {
    return { output: `read-image failed: unsupported image extension ${ext || "(none)"}`, isError: true };
  }
  const absEff = await ctx.effect("fs.absolutePath", { path }, { class: "pure" });
  if (!absEff.ok) return { output: `read-image failed: ${absEff.error}`, isError: true };
  const abs = String((absEff.value as Record<string, unknown> | null)?.abs ?? path);
  const bytesEff = await ctx.effect("fs.readBytes", { path: abs, maxBytes: MAX_RAW }, { class: "pure" });
  if (!bytesEff.ok) return { output: `read-image failed: ${bytesEff.error}`, isError: true };
  const value = (bytesEff.value && typeof bytesEff.value === "object"
    ? (bytesEff.value as Record<string, unknown>)
    : {}) as Record<string, unknown>;
  const base64 = typeof value.dataBase64 === "string" ? value.dataBase64 : "";
  if (base64 === "") return { output: "read-image failed: empty image", isError: true };
  if (base64.length > MAX_BASE64) {
    return { output: `read-image failed: base64 exceeds ${MAX_BASE64} chars`, isError: true };
  }
  const bytes = decodeBase64Prefix(base64, 64);
  const dims = dimensions(bytes, mime);
  if (dims === null) return { output: "read-image failed: invalid image header", isError: true };
  if (dims.width <= 0 || dims.height <= 0 || dims.width > MAX_DIMENSION || dims.height > MAX_DIMENSION) {
    return {
      output: `read-image failed: dimensions ${dims.width}x${dims.height} exceed ${MAX_DIMENSION}x${MAX_DIMENSION}`,
      isError: true,
    };
  }
  return {
    output: [{ type: "image", data: base64, mimeType: mime }],
    details: { path: abs, width: dims.width, height: dims.height, bytes: base64.length },
  };
}
