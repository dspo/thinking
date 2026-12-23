const MAX_SKILLS = 32;
const MAX_SKILL_BYTES = 32768;
const MAX_TOTAL_BYTES = 128 * 1024;
const TRUNCATION_NOTICE = "\n[truncated: this file exceeds the 32768 byte display cap]";

export interface SkillInfo {
  name: string;
  description: string;
  body: string;
}

function metaOf(ctx: StepCtx): Record<string, unknown> {
  const session = (ctx.session ?? {}) as { docs?: Record<string, { value?: unknown } | unknown> };
  const envelope = session.docs?.meta;
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as { value?: unknown }).value
      : envelope;
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

function hostHome(ctx: StepCtx): string {
  const session = (ctx.session ?? {}) as { host?: { home?: string } };
  return typeof session.host?.home === "string" ? session.host.home : "";
}

function truncateBytes(text: string, maxBytes: number): string {
  let bytes = 0;
  let end = 0;
  while (end < text.length) {
    const code = text.codePointAt(end) ?? 0;
    const width = code > 0xffff ? 2 : 1;
    const size = code <= 0x7f ? 1 : code <= 0x7ff ? 2 : code <= 0xffff ? 3 : 4;
    if (bytes + size > maxBytes) break;
    bytes += size;
    end += width;
  }
  return end >= text.length ? text : text.slice(0, end) + TRUNCATION_NOTICE;
}

function parseSkill(raw: string, fallbackName: string): SkillInfo {
  let name = fallbackName;
  let description = "";
  let body = raw;
  if (raw.startsWith("---")) {
    const end = raw.indexOf("\n---", 3);
    if (end >= 0) {
      const header = raw.slice(3, end);
      body = raw.slice(end + 4).replace(/^\r?\n/, "");
      for (const line of header.split(/\r?\n/)) {
        const colon = line.indexOf(":");
        if (colon <= 0) continue;
        const key = line.slice(0, colon).trim();
        let value = line.slice(colon + 1).trim();
        if ((value.startsWith('"') && value.endsWith('"')) || (value.startsWith("'") && value.endsWith("'"))) {
          value = value.slice(1, -1);
        }
        if (key === "name" && value !== "") name = value;
        if (key === "description") description = value;
      }
    }
  }
  return { name, description, body: truncateBytes(body, MAX_SKILL_BYTES) };
}

export function discoverSkills(ctx: StepCtx): SkillInfo[] {
  const meta = metaOf(ctx);
  const roots: string[] = [];
  if (typeof meta.cwd === "string" && meta.cwd !== "") {
    roots.push(`${meta.cwd.replace(/\/$/, "")}/.agents/skills`);
  }
  const home = hostHome(ctx);
  if (home !== "") roots.push(`${home.replace(/\/$/, "")}/.config/thinking/skills`);
  const skills: SkillInfo[] = [];
  const seen = new Set<string>();
  for (const root of roots) {
    for (const entry of ctx.listDir(root)) {
      if (!entry.isDir) continue;
      const raw = ctx.readTextFile(`${root}/${entry.name}/SKILL.md`);
      if (raw === null) continue;
      const skill = parseSkill(raw, entry.name);
      if (seen.has(skill.name)) continue;
      seen.add(skill.name);
      skills.push(skill);
    }
  }
  skills.sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));
  return skills;
}

export function formatSkillsSection(skills: SkillInfo[]): string | undefined {
  if (skills.length === 0) return undefined;
  const parts: string[] = [];
  let totalBytes = 0;
  let omitted = 0;
  for (const skill of skills) {
    if (parts.length >= MAX_SKILLS) {
      omitted += 1;
      continue;
    }
    const header = skill.description !== ""
      ? `# Skill: ${skill.name}\n${skill.description}\n\n`
      : `# Skill: ${skill.name}\n`;
    const text = `${header}${skill.body}`;
    let bytes = 0;
    for (let i = 0; i < text.length; i += 1) {
      const code = text.codePointAt(i) ?? 0;
      if (code > 0xffff) i += 1;
      bytes += code <= 0x7f ? 1 : code <= 0x7ff ? 2 : code <= 0xffff ? 3 : 4;
    }
    if (totalBytes + bytes > MAX_TOTAL_BYTES) {
      omitted += 1;
      continue;
    }
    totalBytes += bytes;
    parts.push(text);
  }
  if (omitted > 0) parts.push(`[skills truncated: ${omitted} omitted (limit ${MAX_SKILLS} skills / ${MAX_TOTAL_BYTES} bytes)]`);
  return parts.join("\n\n");
}

