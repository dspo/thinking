// providers-opencode@0.1.0：OpenCode Go/Zen 接线（命令桥、目录/鉴权/用量）。
import {
  catalogCommand,
  loginApiKeyCommand,
  loginCancelCommand,
  loginCommand,
  loginSelectCommand,
  usageCommand,
} from "./wiring.ts";

export default defineExtension({
  name: "providers-opencode",
  version: "0.1.0",
  descriptions: {
    summary: "OpenCode Go/Zen login, catalog, route auth and usage wiring.",
  },
  commands: [
    { name: "login", run: loginCommand },
    { name: "login_select", run: loginSelectCommand },
    { name: "login_api_key", run: loginApiKeyCommand },
    { name: "login_cancel", run: loginCancelCommand },
    { name: "catalog", run: catalogCommand },
    { name: "usage", run: usageCommand },
  ],
});
