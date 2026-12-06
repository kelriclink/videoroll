import { useEffect, useState } from "react";
import { useConfirm, useToast } from "../components/feedbackContext";
import { Button, Section, SettingsSaveBar } from "../components/ui";
import { useUnsavedChangesGuard } from "../hooks/useUnsavedChangesGuard";
import { fetchJson } from "../lib/http";
import { ORCHESTRATOR_URL } from "../lib/urls";

type StorageRetentionSettings = {
  asset_ttl_days: number;
  capabilities?: {
    native_published_retention_enabled: boolean;
    terminal_cleanup_enabled: boolean;
    legacy_scheduled_cleanup_configured: boolean;
    failed_retention_hours: number;
    manual_cleanup_batch_limit: number;
  };
};
type StorageResourceCleanupResult = {
  matched_tasks: number;
  matched_assets: number;
  matched_subtitles: number;
  deleted_assets: number;
  deleted_subtitles: number;
  deleted_objects: number;
  pending_objects: number;
  deleted_bytes?: number;
  native_deleted_objects?: number;
  youdub_cleaned_tasks?: number;
  youdub_deleted_dirs?: number;
};

export default function SettingsStoragePage() {
  const confirm = useConfirm();
  const toast = useToast();
  const [settings, setSettings] = useState<StorageRetentionSettings | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [cleanupBusy, setCleanupBusy] = useState(false);
  const [cleanupResult, setCleanupResult] = useState<StorageResourceCleanupResult | null>(null);
  const [cleanupProgress, setCleanupProgress] = useState<{active?: boolean; phase?: string; scanned_tasks?: number; matched_tasks?: number; deleted_objects?: number; deleted_bytes?: number; youdub_cleaned_tasks?: number; youdub_bytes?: number} | null>(null);
  useEffect(() => {
    if (!cleanupBusy) return;
    let mounted = true;
    async function poll() {
      try {
        const progress = await fetchJson<NonNullable<typeof cleanupProgress>>(`${ORCHESTRATOR_URL}/maintenance/storage/cleanup-terminal`);
        if (mounted && progress.active) setCleanupProgress(progress);
      } catch { /* The POST response remains authoritative. */ }
    }
    void poll();
    const timer = window.setInterval(() => void poll(), 2000);
    return () => { mounted = false; window.clearInterval(timer); };
  }, [cleanupBusy]);

  const [assetTtlDays, setAssetTtlDays] = useState(0);

  async function refresh() {
    setError(null);
    try {
      const s = await fetchJson<StorageRetentionSettings>(`${ORCHESTRATOR_URL}/settings/storage?include_capabilities=true`);
      setSettings(s);
      setAssetTtlDays(typeof s.asset_ttl_days === "number" ? s.asset_ttl_days : 0);
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    }
  }

  useEffect(() => {
    refresh();
  }, []);

  const capabilities = settings?.capabilities;
  const manualEnabled = capabilities?.terminal_cleanup_enabled === true;
  const batchLimit = capabilities?.manual_cleanup_batch_limit;
  const isDirty = Boolean(settings) && assetTtlDays !== settings?.asset_ttl_days;
  useUnsavedChangesGuard(isDirty, { message: "离开当前页面会丢失尚未保存的存储保留策略。" });

  async function saveRetention() {
    setBusy(true);
    setError(null);
    try {
      await fetchJson(`${ORCHESTRATOR_URL}/settings/storage`, {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ asset_ttl_days: assetTtlDays }),
      });
      await refresh();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  }

  return (
    <div className="space-y-4">
      <div className="px-1">
        <h2 className="text-xl font-semibold tracking-tight text-slate-950">存储</h2>
        <div className="mt-1 text-sm text-slate-600">设置共享文件存储的资源自动清理保留时间。</div>
        {error ? <div className="mt-3 text-sm text-rose-700">{error}</div> : null}
      </div>

      <div className="vr-section">
        <div className="flex items-center justify-between">
          <div className="text-sm font-semibold">当前配置</div>
          <button onClick={() => refresh()} className="rounded border px-3 py-2 text-sm hover:bg-slate-50">
            刷新
          </button>
        </div>
        {!settings ? (
          <div className="mt-2 text-sm text-slate-500">加载中…</div>
        ) : (
          <div className="mt-3 grid gap-3 lg:grid-cols-2">
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">资源保留时间</div>
              <div className="mt-1 text-sm">{settings.asset_ttl_days === 0 ? "永久保留" : `${settings.asset_ttl_days} 天`}</div>
            </div>
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">原生资源定时回收（已发布 / 永久取消）</div>
              <div className="mt-1 text-sm">{capabilities ? (capabilities.native_published_retention_enabled ? "已启用" : "永久保留") : "未知"}</div>
            </div>
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">手动终态资源清理权限</div>
              <div className="mt-1 text-sm">{capabilities ? (manualEnabled ? "已启用" : "后端未授权") : "未知"}</div>
            </div>
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">历史目录定时扫描配置</div>
              <div className="mt-1 text-sm">{capabilities ? (capabilities.legacy_scheduled_cleanup_configured ? "已配置开启" : "已关闭") : "未知"}</div>
            </div>
          </div>
        )}
        <div className="mt-3 text-xs text-slate-500">
          提示：<span className="font-mono">asset_ttl_days</span> 控制已发布和永久取消任务的资源保留期；失败任务使用独立保留期（{capabilities ? `${capabilities.failed_retention_hours} 小时` : "未知"}）。任务记录和发布记录会保留；手动清理不受保留天数限制。
        </div>
      </div>

      <Section>
        <div className="text-sm font-semibold">资源保留策略</div>
        <div className="mt-1 text-xs text-slate-500">修改后通过页面底部保存栏提交；0 表示永久保留。</div>
        <div className="mt-2 grid gap-3 lg:grid-cols-2">
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">资源保留天数（0 = 永久保留）</div>
            <input
              type="number"
              min={0}
              max={3650}
              className="w-full rounded border px-3 py-2 text-sm"
              value={assetTtlDays}
              onChange={(e) => setAssetTtlDays(parseInt(e.target.value || "0", 10))}
            />
          </label>
        </div>
      </Section>

      <div className="rounded-xl border border-rose-200 bg-rose-50 p-4 dark:border-rose-900/60 dark:bg-rose-950/30">
        <div className="mb-2 text-xs font-semibold uppercase tracking-wide text-rose-600 dark:text-rose-300">危险操作 · 不可撤销</div>
        <div className="text-sm font-semibold text-rose-900 dark:text-rose-200">立即清理已结束任务资源</div>
        <div className="mt-1 text-sm text-rose-800 dark:text-rose-300">
          分批删除符合安全条件的已发布、失败或永久取消任务的共享存储文件，包括原视频、成品、字幕、日志和元数据；保留任务、发布和去重记录。每次最多处理 {batchLimit ?? "后端限定数量的"} 个共享存储任务及同等数量的已完成配音缓存；保留可恢复、正在使用、发布保护期内或存在共享引用的资源。
        </div>
        {!manualEnabled ? <div role="status" className="mt-3 text-xs text-amber-700 dark:text-amber-300">{capabilities ? "后端尚未授权手动清理，请联系部署管理员启用该权限。" : "尚未取得后端清理权限，暂不可执行。"}</div> : null}
        <div className="mt-3 flex flex-wrap items-center gap-2">
          <Button
            tone="danger"
            disabled={cleanupBusy || !manualEnabled}
            onClick={async () => {
              const ok = await confirm({
                title: "清理一批已结束任务资源",
                message: `本次最多处理 ${batchLimit ?? "后端限定数量的"} 个共享存储任务及同等数量的已完成配音缓存，永久删除符合安全条件的文件。任务记录仍会保留。此操作不可撤销。`,
                confirmLabel: "确认清理",
                tone: "danger",
              });
              if (!ok) return;
              setCleanupProgress(null);
              setCleanupBusy(true);
              setError(null);
              try {
                const result = await fetchJson<StorageResourceCleanupResult>(`${ORCHESTRATOR_URL}/maintenance/storage/cleanup-terminal`, {
                  method: "POST",
                });
                setCleanupResult(result);
                toast({ kind: "success", title: "本批资源清理已完成", message: `删除对象 ${result.deleted_objects} 个。` });
                await refresh();
              } catch (e: unknown) {
                setError(e instanceof Error ? e.message : String(e));
              } finally {
                setCleanupBusy(false);
              }
            }}
          >
            {cleanupBusy ? "清理中..." : "清理一批已结束任务资源"}
          </Button>
          {cleanupBusy && cleanupProgress ? (
            <span className="text-xs text-rose-800" role="status">
              {cleanupProgress.phase === "youdub" ? "正在回收配音缓存" : "正在扫描共享存储"} · 已扫描 {cleanupProgress.scanned_tasks ?? 0} 个任务，匹配 {cleanupProgress.matched_tasks ?? 0} 个共享任务，删除 {cleanupProgress.deleted_objects ?? 0} 个对象，配音缓存 {cleanupProgress.youdub_cleaned_tasks ?? 0} 个，估计释放 {(((cleanupProgress.deleted_bytes ?? 0) + (cleanupProgress.youdub_bytes ?? 0)) / 1073741824).toFixed(2)} GiB。
            </span>
          ) : null}
          {!cleanupBusy && cleanupResult ? (
            <span className="text-xs text-rose-800">
              已匹配 {cleanupResult.matched_tasks} 个任务，删除 {cleanupResult.deleted_objects} 个对象、{cleanupResult.deleted_assets} 条资产记录。
              {typeof cleanupResult.deleted_bytes === "number" ? ` 估计释放 ${(cleanupResult.deleted_bytes / 1073741824).toFixed(2)} GiB；原生对象 ${cleanupResult.native_deleted_objects ?? 0} 个，配音缓存 ${cleanupResult.youdub_cleaned_tasks ?? 0} 个任务。` : ""}
              {cleanupResult.pending_objects ? ` 仍有 ${cleanupResult.pending_objects} 个对象等待重试。` : ""}
            </span>
          ) : null}
        </div>
      </div>
      <SettingsSaveBar
        dirty={isDirty}
        busy={busy}
        onSave={saveRetention}
        onDiscard={() => {
          if (settings) setAssetTtlDays(settings.asset_ttl_days);
          setError(null);
        }}
        dirtyLabel="有未保存的存储策略修改"
      />
    </div>
  );
}
