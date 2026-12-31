import { taskPresentation } from "../lib/taskPresentation.js";
import { el } from "./ui.js";

export default function StatusBadge({ status, compact = false }) {
  const { label, shortLabel, tone } = taskPresentation(status);
  return el("span", { className: "vr-badge", title: label, "data-tone": tone }, compact ? shortLabel : label);
}
