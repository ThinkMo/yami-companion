import { useRef, useState } from "react";
import { apiFetch } from "@/lib/api";

interface SyncResponse {
  status?: string;
  synced_count?: number;
  errors?: string[];
  message?: string;
}

interface SyncBanner {
  tone: "pending" | "success" | "warning" | "error";
  text: string;
  at?: string;
}

function summarizeSync(response: SyncResponse | null): SyncBanner {
  const count = response?.synced_count ?? 0;
  const errors = Array.isArray(response?.errors) ? response.errors : [];
  const details = errors.filter(Boolean).join("；") || response?.message;
  switch (response?.status) {
    case "unconfigured":
      return { tone: "warning", text: details || "尚未配置钉钉同步会话，请添加会话并绑定孩子" };
    case "failed":
      return { tone: "error", text: details ? `钉钉同步失败：${details}` : "钉钉同步失败，请重试" };
    case "partial":
      return { tone: "warning", text: `钉钉部分同步失败（已入库 ${count} 条）${details ? `：${details}` : ""}` };
    case "no_new":
      return { tone: "success", text: "同步完成：暂无新消息" };
    case "ok":
      return { tone: "success", text: `同步成功：新入库 ${count} 条作业/通知记录` };
    default:
      return { tone: "error", text: "钉钉同步返回未知状态，请重试" };
  }
}

export function useDwsSync(familyId: string) {
  const storageKey = `yami_last_dws_sync:${familyId}`;
  const [banner, setBanner] = useState<SyncBanner | null>(() => {
    try {
      const saved = JSON.parse(localStorage.getItem(storageKey) || "null");
      return saved && typeof saved.text === "string" && typeof saved.at === "string"
        ? saved
        : null;
    } catch {
      return null;
    }
  });
  const syncing = useRef(false);

  async function sync() {
    if (syncing.current) return;
    syncing.current = true;
    setBanner({ tone: "pending", text: "正在同步钉钉家校本和班级群消息…" });
    let result: SyncBanner;
    try {
      const response = await apiFetch<SyncResponse>("/v1/guardian/family/dingtalk/dws-sync", {
        method: "POST",
      });
      result = summarizeSync(response);
    } catch (error) {
      const message = error instanceof Error ? error.message : "请重试";
      result = { tone: "error", text: `钉钉同步失败：${message}` };
    } finally {
      syncing.current = false;
    }
    const completed = { ...result, at: new Date().toISOString() };
    setBanner(completed);
    try {
      localStorage.setItem(storageKey, JSON.stringify(completed));
    } catch {
      // Keep the result visible when storage is unavailable.
    }
  }

  return { banner, sync };
}
