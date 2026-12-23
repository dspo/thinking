// engine:crypto Bun 测试垫片。
import { createHash, randomBytes as nodeRandomBytes } from "node:crypto";

export function randomBytes(n: number): Uint8Array {
  return new Uint8Array(nodeRandomBytes(n));
}

export function sha256(data: string | Uint8Array | ArrayBuffer): string {
  const hash = createHash("sha256");
  if (typeof data === "string") hash.update(data, "utf8");
  else if (data instanceof Uint8Array) hash.update(data);
  else hash.update(new Uint8Array(data));
  return hash.digest("hex");
}
