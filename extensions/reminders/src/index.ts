export {
  BUDGET_REMINDER_LINES,
  buildBudgetReminder,
  buildDoomReminder,
  DOOM_WARN_THRESHOLD,
  evaluateReminders,
  initialReminderState,
  MAX_WARNINGS_PER_TURN,
  type ReminderEvaluation,
  type ReminderEvent,
  type ReminderInputEntry,
  type ReminderOutput,
  type ReminderState,
} from "./logic.ts";

export default defineExtension({
  name: "reminders",
  version: "0.1.0",
  descriptions: { summary: "Runtime budget/doom reminders channel and state machine." },
});
