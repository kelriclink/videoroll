import type { SettingsTranslateController } from "../useSettingsTranslateController";
import { Section, TechnicalDetails } from "../../../components/ui";

export function TranslationTab({ controller }: { controller: SettingsTranslateController }) {
  const {
    defaultTargetLang,
    setDefaultTargetLang,
    defaultStyle,
    setDefaultStyle,
    defaultBatchSize,
    setDefaultBatchSize,
    defaultParallelism,
    setDefaultParallelism,
    summaryModelProviderId,
    summaryModelId,
    setSummaryModel,
    summaryProviders,
    defaultMaxRetries,
    setDefaultMaxRetries,
    defaultEnableSummary,
    setDefaultEnableSummary,
  } = controller;

  return (
    <Section>
      <div>
        <div className="text-sm font-semibold text-slate-950 dark:text-white">通用翻译行为</div>
        <div className="mt-1 text-xs text-slate-500 dark:text-slate-400">
          这里设置翻译风格和默认行为；模型接口统一在上方“模型服务”管理，自动任务使用哪个模型在“自动处理”页面选择。
        </div>
      </div>

      <div className="mt-4 grid gap-3 sm:grid-cols-2">
        <label className="block">
          <div className="mb-1 text-xs text-slate-600 dark:text-slate-300">默认目标语言</div>
          <input
            className="vr-input w-full"
            value={defaultTargetLang}
            onChange={(event) => setDefaultTargetLang(event.target.value)}
            placeholder="zh"
          />
        </label>
        <label className="block">
          <div className="mb-1 text-xs text-slate-600 dark:text-slate-300">默认翻译风格</div>
          <select
            className="vr-input w-full"
            value={defaultStyle}
            onChange={(event) => setDefaultStyle(event.target.value)}
          >
            <option value="口语自然">口语自然</option>
            <option value="正式严谨">正式严谨</option>
            <option value="电商营销">电商营销</option>
          </select>
        </label>
      </div>

      <TechnicalDetails className="mt-4" summary="高级翻译参数">
        <div className="grid gap-3 sm:grid-cols-2">
          <label>
            <div className="mb-1 text-xs text-slate-500">每批字幕数</div>
            <input
              type="number"
              min={1}
              className="vr-input w-full"
              value={defaultBatchSize}
              onChange={(event) => setDefaultBatchSize(parseInt(event.target.value || "1", 10))}
            />
          </label>
          <label>
            <div className="mb-1 text-xs text-slate-500">每个视频并行翻译请求数（1–8）</div>
            <input type="number" min={1} max={8} className="vr-input w-full" value={defaultParallelism}
              onChange={(event) => setDefaultParallelism(Math.max(1, Math.min(8, Number(event.target.value) || 1)))} />
          </label>
          <label>
            <div className="mb-1 text-xs text-slate-500">全视频预摘要模型</div>
            <select className="vr-input w-full" value={JSON.stringify([summaryModelProviderId, summaryModelId])}
              onChange={(event) => { const [provider, model] = JSON.parse(event.target.value) as [string,string]; setSummaryModel(provider, model); }}>
              <option value={JSON.stringify(["",""])}>跟随当前翻译模型</option>
              {summaryProviders.filter(p => p.api_type !== "index_translate").flatMap(p => p.models.map(m => (
                <option key={JSON.stringify([p.id,m.id])} value={JSON.stringify([p.id,m.id])}>{p.name} / {m.id}</option>
              )))}
            </select>
          </label>
          <label>
            <div className="mb-1 text-xs text-slate-500">单批最大重试次数</div>
            <input
              type="number"
              min={0}
              max={10}
              className="vr-input w-full"
              value={defaultMaxRetries}
              onChange={(event) => setDefaultMaxRetries(parseInt(event.target.value || "0", 10))}
            />
          </label>
          <label className="flex items-center gap-2 text-sm sm:col-span-2">
            <input
              type="checkbox"
              checked={defaultEnableSummary}
              onChange={(event) => setDefaultEnableSummary(event.target.checked)}
            />
            启用摘要：并行模式先生成全视频摘要，串行模式保留滚动摘要
          </label>
        </div>
      </TechnicalDetails>

    </Section>
  );
}
