/** Match the local journal store's filename-safe session IDs. */
export function parseSessionId(value: unknown): string {
  if (typeof value !== 'string' || value.length === 0 || value.length > 128 ||
      value.startsWith('.') || /[^A-Za-z0-9_.-]/.test(value)) {
    throw new TypeError('Invalid session ID');
  }
  return value;
}
