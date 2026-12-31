import { subtitleApi } from "../../api.js";
import { Input, Metric, Textarea, el } from "../../components/ui.js";
import { action, actions, blocked, button, caption, card, details, field, grid, section, stack } from "./ui.js";

const groups = [
  ["characters", "人物", { name: "原名", target_name: "译名", aliases: "别名（逗号分隔）", role: "角色", notes: "备注" }],
  ["terminology", "术语", { source: "原文", target: "译文", meaning: "释义" }],
  ["ambiguities", "歧义", { term: "歧义词", resolution: "解决方式" }],
];
const content = value => JSON.stringify([value?.job_id, value?.summary, value?.memory]);

export function quality(c, panel) {
  const { data: d, id, signal } = c;
  const report = stack(), editor = stack(), hint = caption(), affected = caption();
  const refresh = () => c.refresh(["quality", "context"]);
  let latest, base, draft, revision = 0, dirty = false;
  const save = action(c, "保存翻译上下文", () => c.write("翻译上下文已保存", async () => {
    if (!dirty || conflict()) throw new Error("翻译上下文已变化，请重新核对");
    const rev = revision;
    const result = await subtitleApi.updateTranslationContext(id, structuredClone(draft), { signal });
    signal.throwIfAborted();
    if (result.job_id !== base.job_id || d.context?.job_id !== base.job_id) {
      void refresh();
      throw new Error("字幕作业已切换，请刷新核对保存结果");
    }
    c.set("context", result);
    base = result;
    if (rev === revision) reset();
    else update();
    return `检测到 ${result.affected_indices?.length ?? 0} 条字幕受影响`;
  }), { tone: "primary" });
  const retranslate = action(c, "重翻受影响字幕", () => c.write("已提交选择性重翻", async () => {
    const indices = d.context?.affected_indices;
    if (dirty || conflict() || !indices?.length || !indices.every(Number.isSafeInteger)) throw new Error("没有可提交的字幕索引");
    const result = await subtitleApi.retranslate(id, indices, { signal });
    await c.refresh();
    return `${indices.length} 条字幕 · ${result.job_id}`;
  }));
  const discard = button("放弃修改并重新载入", async () => {
    if (await c.feedback.confirm({ title: "放弃翻译上下文修改？", message: "恢复最近读取的服务器内容。", signal }) && !signal.aborted) reset();
  });
  function conflict() {
    return content(base) !== content(d.context) || (d.subtitles[0] && d.subtitles[0].id !== base?.job_id);
  }
  function update() {
    c.mark("context", dirty);
    const count = d.context?.affected_indices?.length ?? 0;
    const stale = conflict();
    hint.textContent = stale && draft ? "字幕作业或服务器内容已变化。保留了本地草稿，请核对后重新载入。" : dirty ? "翻译上下文有未保存的修改。" : "";
    discard.hidden = !dirty;
    affected.textContent = count ? `${count} 条受影响 · 索引 ${d.context.affected_indices.join("、")}` : "暂无待重翻的字幕";
    const unavailable = stale || !c.available("context") || !draft || !c.available("subtitles");
    blocked(c, save, unavailable || !dirty);
    blocked(c, retranslate, unavailable || dirty || !count || d.task?.status === "PUBLISHED");
  }
  function change() { revision++; dirty = true; update(); }
  function group(key, title, labels) {
    const list = stack(), items = draft.memory[key];
    function append(item) {
      const inputs = Object.entries(labels).map(([prop, label]) => field(label, Input({
        value: prop === "aliases" ? (item.aliases ?? []).join("，") : item[prop] ?? "",
        onInput: event => {
          const text = event.target.value;
          item[prop] = prop === "aliases" ? text.split(/[,，]/).map(part => part.trim()).filter(Boolean) : text;
          change();
        },
      })));
      const node = card(grid(inputs), actions(button(`移除${title}`, () => { items.splice(items.indexOf(item), 1); node.remove(); change(); })));
      list.append(node);
    }
    items.forEach(append);
    return stack(actions(el("strong", {}, title), button(`添加${title}`, () => {
      const item = Object.fromEntries(Object.keys(labels).map(name => [name, name === "aliases" ? [] : ""]));
      items.push(item);
      append(item);
      change();
      list.lastElementChild.querySelector("input").focus();
    })), list);
  }
  function reset() {
    dirty = false;
    base = d.context;
    draft = null;
    if (base?.available && base.job_id) {
      draft = { summary: base.summary ?? "", memory: { topic: "", style_notes: "", ...structuredClone(base.memory) } };
      for (const [key] of groups) draft.memory[key] ??= [];
      const input = (label, obj, key, rows) => field(label, Textarea({ rows, value: obj[key], onInput: e => { obj[key] = e.target.value; change(); } }));
      editor.replaceChildren(input("内容概要", draft, "summary", 4), grid(input("主题", draft.memory, "topic", 2), input("风格说明", draft.memory, "style_notes", 2)),
        ...groups.map(args => group(...args)));
    } else editor.replaceChildren(caption("暂无可编辑的翻译上下文"));
    update();
  }
  c.watch("subtitles", () => {
    const job = d.subtitles[0];
    const key = `${job?.id}:${job?.status}:${job?.updated_at}`;
    if (key === latest) return;
    latest = key;
    if (["completed", "succeeded", "done"].includes(job?.status)) void refresh();
    update();
  });
  c.watch("context", () => dirty ? update() : reset());
  c.watch("task errors", update);
  c.watch("quality", () => {
    const r = d.quality?.report;
    if (!r) { report.replaceChildren(caption("暂无质量报告。字幕作业完成后自动读取。")); return; }
    report.replaceChildren(grid(Metric({ label: "质量得分", value: r.score, tone: r.score >= 90 ? "success" : r.score >= 75 ? "warning" : "danger" }),
      Metric({ label: "字幕段数", value: r.segment_count, detail: `原文 ${r.source_segment_count ?? "—"} · 译文 ${r.translation_segment_count ?? "—"}` })),
      actions(Object.entries(r.metrics ?? {}).map(([name, value]) => el("span", { className: "vr-chip" }, `${name}：${value}`))),
      ...(r.issues ?? []).slice(0, 12).map(item => caption(`#${item.idx ?? "—"} · ${item.type} · ${item.value ?? "—"} · 期望 ${item.expected ?? "—"}`)),
      details({ job_id: d.quality.job_id, adaptive_profile: r.adaptive_profile, context: r.context }, "作业、自适应阈值及上下文统计"));
  });
  panel.append(section("字幕质量分析", report, button("刷新报告", refresh)), section("翻译上下文", [editor, hint, affected, actions(save, discard, retranslate)]));
}
