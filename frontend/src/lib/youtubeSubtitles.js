export function normalizeYouTubeSubtitleMode(value, legacyPrefer) {
  const mode = String(value ?? "").trim().toLowerCase();
  if (["off", "target", "auto_source"].includes(mode)) return mode;
  return legacyPrefer === false ? "off" : "target";
}
