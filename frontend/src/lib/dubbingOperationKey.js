/** One-shot idempotency key, not a credential. Works on non-secure LAN origins. */
export function createYouDubOperationKey() {
  const prefix = `youdub-native:${Date.now().toString(36)}`;
  if (typeof globalThis.crypto?.getRandomValues === "function") {
    const bytes = new Uint8Array(16);
    globalThis.crypto.getRandomValues(bytes);
    return `${prefix}:${Array.from(bytes, (byte) => byte.toString(16).padStart(2, "0")).join("")}`;
  }
  return `${prefix}:${Math.random().toString(36).slice(2)}${Math.random().toString(36).slice(2)}`;
}
