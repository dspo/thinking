import { discoverSkills, formatSkillsSection } from "./skills.ts";

export default defineExtension({
  name: "skills",
  version: "0.1.0",
  descriptions: { summary: "Skill discovery and system sections." },
  sections: [
    {
      name: "skills",
      order: 60,
      render: (arg) => {
        if (!arg.ctx) return undefined;
        return formatSkillsSection(discoverSkills(arg.ctx));
      },
    },
  ],
});
