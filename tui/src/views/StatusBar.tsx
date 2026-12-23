import { Box, Text } from "ink";
import {
  cacheHitRate,
  contextTokens,
  isBusy,
  liveStatus,
  modelLabel,
  sessionTitle,
  type TuiState,
} from "../store.ts";

export interface StatusBarProps {
  state: TuiState;
}

export function StatusBar({ state }: StatusBarProps) {
  const tokens = contextTokens(state);
  const cache = Math.round(cacheHitRate(state) * 100);
  const model = modelLabel(state);
  const busy = isBusy(state);
  return (
    <Box>
      <Text bold color="cyan">
        {sessionTitle(state)}
      </Text>
      <Text dimColor> │ </Text>
      <Text>{model !== "" ? model : "no model"}</Text>
      <Text dimColor> │ </Text>
      <Text color={busy ? "yellow" : "green"}>{liveStatus(state)}</Text>
      <Text dimColor> │ ctx {tokens} tok │ cache {cache}% │ wake </Text>
      <Text color={state.wake.active ? "yellow" : "gray"}>
        {state.wake.active ? `active${state.wake.at !== null ? `@${state.wake.at}` : ""}` : "idle"}
      </Text>
      <Text dimColor> │ ? help</Text>
    </Box>
  );
}
