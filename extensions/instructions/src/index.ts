import { discoverProjectFiles, formatProjectContextSection } from "./project_context.ts";

export default defineExtension({
  name: "instructions",
  version: "0.1.0",
  descriptions: { summary: "Project AGENTS*.md discovery and project_context section." },
  sections: [
    {
      name: "project_context",
      order: 50,
      render: (arg) => {
        if (!arg.ctx) return undefined;
        return formatProjectContextSection(discoverProjectFiles(arg.ctx));
      },
    },
  ],
});
