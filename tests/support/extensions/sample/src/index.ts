export default defineExtension({
  name: "sample",
  version: "0.1.0",
  tasks: [
    {
      name: "sample-task",
      version: "0.1.0",
      phases: {
        run(ctx) {
          return { kind: "done", result: { taskId: ctx.taskId } };
        },
      },
    },
  ],
  tools: [
    {
      name: "sample_echo",
      description: "Echo text.",
      parameters: { type: "object", properties: { text: { type: "string" } } },
      replay: { class: "pure" },
      requires: [],
      readOnly: true,
      execute(args) {
        const text = (args as { text?: string }).text ?? "";
        return { output: text };
      },
    },
  ],
  commands: [
    {
      name: "sample_command",
      run() {
        return { result: { ok: true } };
      },
    },
  ],
});
