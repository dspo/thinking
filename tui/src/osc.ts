// 终端 OSC 序列：OSC 8 超链接与 OSC 52 剪贴板（纯函数，便于单测）。
export function osc8Link(label: string, url: string): string {
  if (url === "") return label;
  return `\u001b]8;;${url}\u0007${label}\u001b]8;;\u0007`;
}

export function base64Text(text: string): string {
  return Buffer.from(text, "utf8").toString("base64");
}

/** OSC 52：写入系统剪贴板（终端支持时）；调用方负责写入 stdout。 */
export function osc52Copy(text: string): string {
  return `\u001b]52;c;${base64Text(text)}\u0007`;
}

export function stripOsc(text: string): string {
  return text.replace(/\u001b\]8;;[^\u0007]*\u0007/g, "").replace(/\u001b\]52;[^\u0007]*\u0007/g, "");
}
