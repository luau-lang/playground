export function formatObjectKey(key: string): string {
  if (/^[a-zA-Z_][a-zA-Z0-9_]*$/.test(key)) return key;
  // shortcut: numeric-looking string keys are indistinguishable in the JSON payload.
  if (/^-?(0|[1-9]\d*)$/.test(key)) return "[" + key + "]";
  return "[" + JSON.stringify(key) + "]";
}
