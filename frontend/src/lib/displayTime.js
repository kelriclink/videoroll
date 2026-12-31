// Browser-local time, with the offset at the event (including summer time).
const clock = new Intl.DateTimeFormat("zh-CN", {
  year: "numeric", month: "2-digit", day: "2-digit", hour: "2-digit", minute: "2-digit", second: "2-digit",
  hourCycle: "h23", timeZoneName: "shortOffset",
});

export function dateText(value) {
  const time = value && Date.parse(value);
  return Number.isFinite(time) ? clock.format(time) : "—";
}

export function waitText(value) {
  if (!Number.isFinite(value) || value < 0) return "—";
  const seconds = Math.floor(value), minutes = Math.floor(seconds / 60), hours = Math.floor(minutes / 60);
  if (hours >= 24) return `${Math.floor(hours / 24)} 天${hours % 24 ? ` ${hours % 24} 小时` : ""}`;
  if (hours) return `${hours} 小时${minutes % 60 ? ` ${minutes % 60} 分` : ""}`;
  return minutes ? `${minutes} 分钟` : `${seconds} 秒`;
}
