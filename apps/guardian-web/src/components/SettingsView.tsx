import { useCallback, useEffect, useLayoutEffect, useRef, useState } from "react";
import {
  Bell,
  Camera,
  Cloud,
  Cpu,
  Download,
  Eye,
  EyeOff,
  Plus,
  RefreshCw,
  Save,
  Send,
  Trash2,
  Upload,
  UserPlus,
} from "lucide-react";
import { PetHousePanel } from "@/components/PetHousePanel";
import { TimetableGrid } from "@/components/TimetableGrid";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogHeader,
  DialogTitle,
} from "@/components/ui/dialog";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import {
  Select,
  SelectContent,
  SelectGroup,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import { Separator } from "@/components/ui/separator";
import { Switch } from "@/components/ui/switch";
import { Tabs, TabsContent, TabsList, TabsTrigger } from "@/components/ui/tabs";
import { apiFetch, getStudentId, type CustomTaskItem, type RoutineItem, type Student } from "@/lib/api";
import type { useDwsSync } from "@/lib/useDwsSync";
import { useGuardianData } from "@/lib/useGuardianData";

interface SettingsViewProps {
  student: Student | null;
  students: Student[];
  dwsSync: ReturnType<typeof useDwsSync>;
  activeSubTab: string;
  onSubTabChange: (sub: string) => void;
  onRefreshStudents: () => Promise<unknown>;
  onToast: (msg: string, tone?: "ok" | "err") => void;
}

const WEEKDAYS = [
  { key: "1", label: "周一" },
  { key: "2", label: "周二" },
  { key: "3", label: "周三" },
  { key: "4", label: "周四" },
  { key: "5", label: "周五" },
];

const PET_BREEDS = [
  "星云小龙",
  "棉花糖云",
  "麻薯灵狐",
  "泡芙水豚",
  "宇航企鹅",
  "呆萌恐龙",
  "雷电机甲",
  "极光星龙",
  "樱花灵狐",
];

interface CatalogSubject {
  key: string;
  label: string;
  versions: string[];
}

interface ClassGroupRow {
  student_id: string;
  conversation_id: string;
  teachers: Record<string, string>;
  student_rules: Record<string, string[]>;
}

interface SyncSourceStatus {
  student_id?: string;
  conversation_id?: string;
  status?: string;
  last_received_at?: string | null;
  last_success_at?: string | null;
}

interface WebhookConfig {
  dingtalk_webhook_url?: string;
  dingtalk_app_id?: string;
  dingtalk_app_secret_configured?: boolean;
  dingtalk_class_group_id?: string;
  class_groups?: ClassGroupRow[];
  sync_sources?: SyncSourceStatus[];
  quiet_start?: string;
  quiet_end?: string;
  recent_alerts?: Array<{
    id?: string;
    status?: string;
    summary?: string;
    created_at?: string;
  }>;
}

interface BoundDevice {
  id: string;
  hardware_uid?: string;
  has_camera?: boolean;
  firmware_version?: string;
  active_student_id?: string | null;
  online?: boolean;
  profile_seen_at?: string | null;
}

interface CapabilitiesInfo {
  profile?: string;
  llm_provider?: string;
  voice_provider?: string;
  cloud_tts_enabled?: boolean;
  cloud_asr_enabled?: boolean;
  mcp_enabled?: boolean;
  migration_supported?: boolean;
}

function webhookStatusLabel(status?: string): string {
  switch (status) {
    case "sent": return "已发送";
    case "deferred_quiet": return "安静时段结束后发送";
    case "no_webhook": return "尚未配置家庭群 Webhook";
    case "invalid_webhook": return "家庭群 Webhook 地址无效";
    case "pending":
    case "sending": return "等待投递";
    case undefined: return "状态未知";
    default: return "投递失败";
  }
}

function formatLocalTime(iso?: string | null): string {
  if (!iso) return "暂无";
  const normalized = /Z|[+-]\d\d:\d\d$/.test(iso) ? iso : `${iso}Z`;
  const d = new Date(normalized);
  if (Number.isNaN(d.getTime())) return iso.slice(0, 16).replace("T", " ");
  const pad = (n: number) => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(
    d.getMinutes()
  )}`;
}

function teachersToText(teachers: Record<string, string>): string {
  return Object.entries(teachers || {})
    .map(([k, v]) => `${k}=${v}`)
    .join(", ");
}

function textToTeachers(raw: string): Record<string, string> {
  const out: Record<string, string> = {};
  for (const part of raw.split(/[,，;\n]/)) {
    const trimmed = part.trim();
    if (!trimmed) continue;
    const eq = trimmed.indexOf("=");
    if (eq > 0) {
      const k = trimmed.slice(0, eq).trim();
      const v = trimmed.slice(eq + 1).trim();
      if (k && v) out[k] = v;
    }
  }
  return out;
}

export function SettingsView({
  student,
  students,
  dwsSync,
  activeSubTab,
  onSubTabChange,
  onRefreshStudents,
  onToast,
}: SettingsViewProps) {
  const studentId = getStudentId(student);
  const { banner: dwsSyncBanner, sync } = dwsSync;
  const syncingDws = dwsSyncBanner?.tone === "pending";
  const lifecycle = useRef<AbortController | null>(null);
  useLayoutEffect(() => {
    const controller = new AbortController();
    lifecycle.current = controller;
    return () => controller.abort();
  }, []);

  // Sub-tab 1: Profile
  const [name, setName] = useState(student?.name || "");
  const [grade, setGrade] = useState(String(student?.grade || 4));
  const [subBooks, setSubBooks] = useState<Record<string, string>>(
    student?.subject_textbooks || {}
  );
  const [voiceprint, setVoiceprint] = useState(student?.voiceprint_consent ?? false);
  const [cameraConsent, setCameraConsent] = useState(student?.camera_consent ?? false);
  const loadCatalog = useCallback(async (signal: AbortSignal) => {
    const result = await apiFetch<{ subjects: CatalogSubject[] }>(
      `/v1/guardian/catalog/textbooks?grade=${grade}`, { signal }
    );
    return result.subjects || [];
  }, [grade]);
  const catalog = useGuardianData(loadCatalog).data || [];
  const [savingProfile, setSavingProfile] = useState(false);

  // Add student dialog
  const [addStudentOpen, setAddStudentOpen] = useState(false);
  const [newStuName, setNewStuName] = useState("");
  const [newStuGrade, setNewStuGrade] = useState("4");

  // Sub-tab 2: Timetable & Routines
  const [timetable, setTimetable] = useState<Record<string, string[]>>({
    "1": [],
    "2": [],
    "3": [],
    "4": [],
    "5": [],
  });
  const [savingTimetable, setSavingTimetable] = useState(false);
  const [routines, setRoutines] = useState<RoutineItem[]>([]);
  const [rTitle, setRTitle] = useState("");
  const [rTime, setRTime] = useState("17:10");
  const [rDingtalk, setRDingtalk] = useState(true);
  const [rMosaico, setRMosaico] = useState(true);

  const [customTasks, setCustomTasks] = useState<CustomTaskItem[]>([]);
  const [ctTitle, setCtTitle] = useState("");
  const [ctCadence, setCtCadence] = useState<"once" | "daily" | "weekdays">("once");
  const [ctFilter, setCtFilter] = useState<"all" | "active" | "paused">("all");
  const [ocrLoading, setOcrLoading] = useState(false);

  // Sub-tab 3: Devices & DingTalk (Full Parity!)
  const [pairCode, setPairCode] = useState("");
  const [claiming, setClaiming] = useState(false);
  const [devices, setDevices] = useState<BoundDevice[]>([]);
  const [switchingDeviceId, setSwitchingDeviceId] = useState<string | null>(null);

  const [dtAppId, setDtAppId] = useState("");
  const [dtAppSecret, setDtAppSecret] = useState("");
  const [showDtSecret, setShowDtSecret] = useState(false);
  const [dtSecretConfigured, setDtSecretConfigured] = useState(false);
  const [classGroups, setClassGroups] = useState<ClassGroupRow[]>([]);
  const [quietStart, setQuietStart] = useState("21:00");
  const [quietEnd, setQuietEnd] = useState("07:30");
  const [webhookUrl, setWebhookUrl] = useState("");
  const [webhookMeta, setWebhookMeta] = useState<WebhookConfig | null>(null);
  const [savingDt, setSavingDt] = useState(false);

  // Sub-tab 5: Backend & Migration
  const [caps, setCaps] = useState<CapabilitiesInfo | null>(null);
  const [importing, setImporting] = useState(false);

  useEffect(() => {
    if (!student) return;
    setName(student.name);
    setGrade(String(student.grade));
    setSubBooks(student.subject_textbooks || {});
    setVoiceprint(student.voiceprint_consent);
    setCameraConsent(student.camera_consent);
  }, [student]);

  async function loadWebhookConfig() {
    const signal = lifecycle.current?.signal;
    if (!signal || signal.aborted) return;
    try {
      const w = await apiFetch<WebhookConfig>("/v1/guardian/family/webhook", { signal });
      if (signal.aborted) return;
      setWebhookMeta(w);
      setWebhookUrl(w.dingtalk_webhook_url || "");
      setDtAppId(w.dingtalk_app_id || "");
      setDtSecretConfigured(Boolean(w.dingtalk_app_secret_configured));
      setClassGroups(Array.isArray(w.class_groups) ? w.class_groups : []);
      setQuietStart(w.quiet_start || "21:00");
      setQuietEnd(w.quiet_end || "07:30");
    } catch {
      // ignore
    }
  }

  async function loadDevices() {
    const signal = lifecycle.current?.signal;
    if (!signal || signal.aborted) return;
    try {
      const me = await apiFetch<{ devices?: BoundDevice[] }>("/v1/auth/me", { signal });
      if (!signal.aborted) setDevices(Array.isArray(me?.devices) ? me.devices : []);
    } catch {
      if (!signal.aborted) setDevices([]);
    }
  }

  useEffect(() => {
    const signal = lifecycle.current?.signal;
    if (!studentId || !signal) return;
    apiFetch<{ schedule?: Record<string, string[]> }>(
      `/v1/guardian/students/${studentId}/timetable`, { signal }
    )
      .then((res) => {
        if (signal.aborted) return;
        const sc = res.schedule || {};
        setTimetable({
          "1": Array.isArray(sc["1"]) ? sc["1"] : [],
          "2": Array.isArray(sc["2"]) ? sc["2"] : [],
          "3": Array.isArray(sc["3"]) ? sc["3"] : [],
          "4": Array.isArray(sc["4"]) ? sc["4"] : [],
          "5": Array.isArray(sc["5"]) ? sc["5"] : [],
        });
      })
      .catch(() => {});

    apiFetch<CustomTaskItem[]>(`/v1/guardian/students/${studentId}/custom-tasks`, { signal })
      .then((rows) => { if (!signal.aborted) setCustomTasks(Array.isArray(rows) ? rows : []); })
      .catch(() => {});
  }, [studentId]);

  useEffect(() => {
    const signal = lifecycle.current?.signal;
    if (!signal) return;
    void loadWebhookConfig();
    void loadDevices();

    apiFetch<RoutineItem[]>("/v1/guardian/routines", { signal })
      .then((rows) => { if (!signal.aborted) setRoutines(Array.isArray(rows) ? rows : []); })
      .catch(() => {});

    apiFetch<CapabilitiesInfo>("/v1/capabilities", { signal })
      .then((c) => { if (!signal.aborted) setCaps(c); })
      .catch(() => {});
  }, []);

  async function saveProfile(e: React.FormEvent) {
    e.preventDefault();
    if (!studentId) return;
    setSavingProfile(true);
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/settings`, {
        method: "PATCH",
        body: JSON.stringify({
          name: name.trim(),
          grade: Number(grade),
          subject_textbooks: subBooks,
          voiceprint_consent: voiceprint,
          camera_consent: cameraConsent,
        }),
      });
      onToast("学生档案已保存");
      await onRefreshStudents();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "保存失败", "err");
    } finally {
      setSavingProfile(false);
    }
  }

  async function handleAddStudent(e: React.FormEvent) {
    e.preventDefault();
    if (!newStuName.trim()) return;
    try {
      await apiFetch("/v1/guardian/students", {
        method: "POST",
        body: JSON.stringify({ name: newStuName.trim(), grade: Number(newStuGrade) }),
      });
      setAddStudentOpen(false);
      setNewStuName("");
      onToast("已添加新孩子");
      await onRefreshStudents();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "添加失败", "err");
    }
  }

  async function handleTimetablePhoto(file: File) {
    if (!studentId) return;
    setOcrLoading(true);
    try {
      const dataUrl = await new Promise<string>((resolve, reject) => {
        const reader = new FileReader();
        reader.onload = () => resolve(String(reader.result || ""));
        reader.onerror = () => reject(new Error("读取图片失败"));
        reader.readAsDataURL(file);
      });
      if (lifecycle.current?.signal.aborted) return;
      const res = await apiFetch<{ schedule: Record<string, string[]>; provider?: string }>(
        `/v1/guardian/students/${studentId}/timetable/ocr`,
        {
          method: "POST",
          body: JSON.stringify({ image_base64: dataUrl }),
        }
      );
      setTimetable({
        "1": Array.isArray(res.schedule?.["1"]) ? res.schedule["1"] : [],
        "2": Array.isArray(res.schedule?.["2"]) ? res.schedule["2"] : [],
        "3": Array.isArray(res.schedule?.["3"]) ? res.schedule["3"] : [],
        "4": Array.isArray(res.schedule?.["4"]) ? res.schedule["4"] : [],
        "5": Array.isArray(res.schedule?.["5"]) ? res.schedule["5"] : [],
      });
      onToast("课表图片识别完成，请核对后点击「保存课表」");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "课表识别失败", "err");
    } finally {
      setOcrLoading(false);
    }
  }

  async function revokeCameraAndPurge() {
    if (!studentId) return;
    if (!window.confirm("确定关闭摄像头授权并清空该孩子的历史照片？")) return;
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/settings`, {
        method: "PATCH",
        body: JSON.stringify({ camera_consent: false }),
      });
      setCameraConsent(false);
      onToast("已撤回摄像头授权并清空历史照片");
      await onRefreshStudents();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "操作失败", "err");
    }
  }

  async function saveTimetable() {
    if (!studentId) return;
    setSavingTimetable(true);
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/timetable`, {
        method: "PUT",
        body: JSON.stringify({ schedule: timetable }),
      });
      onToast("每周课程表已保存");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "课表保存失败", "err");
    } finally {
      setSavingTimetable(false);
    }
  }

  async function addRoutine(e: React.FormEvent) {
    e.preventDefault();
    if (!rTitle.trim()) return;
    try {
      const created = await apiFetch<RoutineItem>("/v1/guardian/routines", {
        method: "POST",
        body: JSON.stringify({
          title: rTitle.trim(),
          time_hhmm: rTime,
          days_of_week: [1, 2, 3, 4, 5],
          notify_dingtalk: rDingtalk,
          notify_mosaico: rMosaico,
          student_id: studentId || null,
        }),
      });
      setRoutines((prev) => [created, ...prev]);
      setRTitle("");
      onToast("已添加定时提醒");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "添加失败", "err");
    }
  }

  async function toggleRoutine(r: RoutineItem, enabled: boolean) {
    try {
      await apiFetch(`/v1/guardian/routines/${r.id}`, {
        method: "PATCH",
        body: JSON.stringify({ enabled }),
      });
      setRoutines((prev) => prev.map((x) => (x.id === r.id ? { ...x, enabled } : x)));
    } catch (err) {
      onToast(err instanceof Error ? err.message : "更新失败", "err");
    }
  }

  async function deleteRoutine(id: string) {
    try {
      await apiFetch(`/v1/guardian/routines/${id}`, { method: "DELETE" });
      setRoutines((prev) => prev.filter((x) => x.id !== id));
      onToast("已删除定时提醒");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "删除失败", "err");
    }
  }

  async function addCustomTask(e: React.FormEvent) {
    e.preventDefault();
    if (!studentId || !ctTitle.trim()) return;
    try {
      const created = await apiFetch<CustomTaskItem>(
        `/v1/guardian/students/${studentId}/custom-tasks`,
        {
          method: "POST",
          body: JSON.stringify({ title: ctTitle.trim(), cadence: ctCadence }),
        }
      );
      setCustomTasks((prev) => [created, ...prev]);
      setCtTitle("");
      onToast(
        ctCadence === "once"
          ? "已添加单次任务（将显示在今日页）"
          : ctCadence === "daily"
          ? "已添加每日周期任务"
          : "已添加工作日周期任务"
      );
    } catch (err) {
      onToast(err instanceof Error ? err.message : "添加失败", "err");
    }
  }

  async function toggleCustomTaskStatus(ct: CustomTaskItem, active: boolean) {
    if (!studentId) return;
    try {
      const updated = await apiFetch<CustomTaskItem>(
        `/v1/guardian/students/${studentId}/custom-tasks/${ct.id}`,
        {
          method: "PATCH",
          body: JSON.stringify({ status: active ? "active" : "paused" }),
        }
      );
      setCustomTasks((prev) => prev.map((x) => (x.id === ct.id ? updated : x)));
    } catch (err) {
      onToast(err instanceof Error ? err.message : "更新失败", "err");
    }
  }

  async function deleteCustomTask(id: string) {
    if (!studentId) return;
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/custom-tasks/${id}`, {
        method: "DELETE",
      });
      setCustomTasks((prev) => prev.filter((x) => x.id !== id));
      onToast("已删除自定义任务");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "删除失败", "err");
    }
  }

  async function claimDevice(e: React.FormEvent) {
    e.preventDefault();
    if (!pairCode.trim()) return;
    setClaiming(true);
    try {
      await apiFetch("/v1/auth/devices/claim", {
        method: "POST",
        body: JSON.stringify({ pairing_code: pairCode.trim() }),
      });
      setPairCode("");
      onToast("Mosaico 设备绑定成功");
      await loadDevices();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "绑定失败", "err");
    } finally {
      setClaiming(false);
    }
  }

  async function revokeDevice(id: string) {
    if (!window.confirm("确定解绑该 Mosaico 设备？")) return;
    try {
      await apiFetch(`/v1/auth/devices/${encodeURIComponent(id)}/revoke`, { method: "POST" });
      onToast("已解绑设备");
      await loadDevices();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "解绑失败", "err");
    }
  }

  async function switchDeviceStudent(deviceId: string, targetStudentId: string) {
    if (!targetStudentId) return;
    setSwitchingDeviceId(deviceId);
    try {
      await apiFetch(`/v1/auth/devices/${encodeURIComponent(deviceId)}/active-student`, {
        method: "POST",
        body: JSON.stringify({ student_id: targetStudentId }),
      });
      onToast("已切换设备当前孩子");
      await loadDevices();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "切换失败", "err");
    } finally {
      setSwitchingDeviceId(null);
    }
  }

  function addClassGroupRow() {
    setClassGroups((prev) => [
      ...prev,
      {
        student_id: studentId || getStudentId(students[0]),
        conversation_id: "",
        teachers: {},
        student_rules: {},
      },
    ]);
  }

  async function saveWebhook(e: React.FormEvent) {
    e.preventDefault();
    setSavingDt(true);
    try {
      const payload: Record<string, unknown> = {
        dingtalk_webhook_url: webhookUrl.trim(),
        dingtalk_app_id: dtAppId.trim(),
        quiet_start: quietStart,
        quiet_end: quietEnd,
        class_groups: classGroups
          .filter((g) => g.conversation_id.trim())
          .map((g) => ({
            student_id: g.student_id,
            conversation_id: g.conversation_id.trim(),
            teachers: g.teachers || {},
            student_rules: g.student_rules || {},
          })),
      };
      if (dtAppSecret.trim()) {
        payload.dingtalk_app_secret = dtAppSecret.trim();
      }
      await apiFetch<WebhookConfig>("/v1/guardian/family/webhook", {
        method: "PATCH",
        body: JSON.stringify(payload),
      });
      setDtAppSecret("");
      await loadWebhookConfig();
      onToast("钉钉集成与同步会话配置已保存");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "保存失败", "err");
    } finally {
      setSavingDt(false);
    }
  }

  async function testWebhook() {
    try {
      const result = await apiFetch<{ status: string }>("/v1/guardian/family/webhook/test", { method: "POST" });
      onToast(webhookStatusLabel(result.status),
        ["sent", "deferred_quiet", "pending", "sending"].includes(result.status) ? "ok" : "err");
      await loadWebhookConfig();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "测试失败", "err");
    }
  }

  async function syncDwsNow() {
    await sync();
    await loadWebhookConfig();
  }

  async function exportBundle() {
    try {
      const data = await apiFetch<unknown>("/v1/guardian/family/export");
      const blob = new Blob([JSON.stringify(data, null, 2)], { type: "application/json" });
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url;
      a.download = `yami-family-bundle-${new Date().toISOString().slice(0, 10)}.json`;
      a.click();
      URL.revokeObjectURL(url);
      onToast("已导出家庭迁移包");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "导出失败", "err");
    }
  }

  async function importBundle(file: File) {
    setImporting(true);
    try {
      const text = await file.text();
      if (lifecycle.current?.signal.aborted) return;
      const parsed = JSON.parse(text);
      await apiFetch("/v1/guardian/family/import", {
        method: "POST",
        body: JSON.stringify(parsed),
      });
      onToast("家庭迁移包导入成功");
      await onRefreshStudents();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "导入失败", "err");
    } finally {
      setImporting(false);
    }
  }

  const latestAlert = webhookMeta?.recent_alerts?.[0];
  const syncSources = webhookMeta?.sync_sources || [];

  const studentNameById = (sid?: string) =>
    students.find((s) => getStudentId(s) === sid)?.name || sid || "默认学生";

  return (
    <div className="flex flex-col gap-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-col gap-1">
          <h1 className="text-xl font-semibold tracking-tight">设置</h1>
          <p className="text-xs text-muted-foreground">
            管理孩子档案、课表与定时提醒、Mosaico 与钉钉家校本同步、宠物小屋及家庭迁移
          </p>
        </div>
        <Button variant="outline" size="sm" onClick={() => setAddStudentOpen(true)}>
          <UserPlus className="size-3.5" />
          添加孩子
        </Button>
      </div>

      <Tabs value={activeSubTab} onValueChange={onSubTabChange} className="w-full">
        <TabsList className="flex-wrap h-auto">
          <TabsTrigger value="profile">孩子档案</TabsTrigger>
          <TabsTrigger value="schedule">课表与定时提醒</TabsTrigger>
          <TabsTrigger value="devices">设备与钉钉</TabsTrigger>
          <TabsTrigger value="pet">宠物小屋</TabsTrigger>
          <TabsTrigger value="backend">后端与迁移</TabsTrigger>
        </TabsList>

        {/* Sub-tab 1: Profile */}
        <TabsContent value="profile">
          <Card>
            <CardHeader>
              <CardTitle>学生档案与教材版本</CardTitle>
              <CardDescription>
                修改教材版本后，听写词库与单元学情目录将自动切换至对应版本。
              </CardDescription>
            </CardHeader>
            <CardContent>
              <form onSubmit={saveProfile} className="flex flex-col gap-5">
                <div className="grid grid-cols-1 sm:grid-cols-2 gap-4">
                  <div className="flex flex-col gap-1.5">
                    <Label htmlFor="stu-name">孩子姓名 / 昵称</Label>
                    <Input
                      id="stu-name"
                      value={name}
                      onChange={(e) => setName(e.target.value)}
                      required
                    />
                  </div>
                  <div className="flex flex-col gap-1.5">
                    <Label>年级</Label>
                    <Select value={grade} onValueChange={setGrade}>
                      <SelectTrigger>
                        <SelectValue />
                      </SelectTrigger>
                      <SelectContent>
                        <SelectGroup>
                          {[1, 2, 3, 4, 5, 6].map((g) => (
                            <SelectItem key={g} value={String(g)}>
                              {g} 年级
                            </SelectItem>
                          ))}
                        </SelectGroup>
                      </SelectContent>
                    </Select>
                  </div>
                </div>

                <Separator />

                <div className="flex flex-col gap-3">
                  <span className="text-xs font-medium text-muted-foreground">各科教材版本</span>
                  <div className="grid grid-cols-1 sm:grid-cols-2 gap-4">
                    {catalog.map((sub) => (
                      <div key={sub.key} className="flex flex-col gap-1.5">
                        <Label>{sub.label}</Label>
                        <Select
                          value={subBooks[sub.key] || sub.versions[0] || ""}
                          onValueChange={(val) =>
                            setSubBooks((prev) => ({ ...prev, [sub.key]: val }))
                          }
                        >
                          <SelectTrigger>
                            <SelectValue placeholder="选择教材版本" />
                          </SelectTrigger>
                          <SelectContent>
                            <SelectGroup>
                              {sub.versions.map((v) => (
                                <SelectItem key={v} value={v}>
                                  {v}
                                </SelectItem>
                              ))}
                            </SelectGroup>
                          </SelectContent>
                        </Select>
                      </div>
                    ))}
                  </div>
                </div>

                <Separator />

                <div className="flex flex-col gap-4">
                  <div className="flex items-center justify-between gap-4">
                    <div className="flex flex-col gap-0.5">
                      <Label>声纹识别（待接入）</Label>
                      <span className="text-xs text-muted-foreground">
                        当前请在桌宠上手动切换孩子
                      </span>
                    </div>
                    <Switch checked={voiceprint} onCheckedChange={setVoiceprint} disabled={!voiceprint} />
                  </div>
                  <div className="flex items-center justify-between gap-4">
                    <div className="flex flex-col gap-0.5">
                      <Label>摄像头按需授权</Label>
                      <span className="text-xs text-muted-foreground">
                        用于拍题、书桌查看和主动提交作业照片
                      </span>
                    </div>
                    <div className="flex items-center gap-2.5 shrink-0">
                      <Switch checked={cameraConsent} onCheckedChange={setCameraConsent} />
                      <Button
                        type="button"
                        variant="outline"
                        size="sm"
                        className="text-destructive hover:text-destructive"
                        onClick={revokeCameraAndPurge}
                      >
                        清空照片
                      </Button>
                    </div>
                  </div>
                </div>

                <div className="flex justify-end">
                  <Button type="submit" disabled={savingProfile}>
                    <Save className="size-3.5" />
                    {savingProfile ? "保存中..." : "保存档案"}
                  </Button>
                </div>
              </form>
            </CardContent>
          </Card>
        </TabsContent>

        {/* Sub-tab 2: Timetable, Custom Tasks & Routines */}
        <TabsContent value="schedule" className="flex flex-col gap-4">
          <Card>
            <CardHeader className="flex-row flex-wrap items-center justify-between gap-3 space-y-0">
              <div className="flex flex-col gap-1">
                <CardTitle>自定义任务（单次 / 周期）</CardTitle>
                <CardDescription>
                  在此统一配置临时单次加练或每天/工作日周期习惯，将自动出现在「今日」页供孩子打卡
                </CardDescription>
              </div>
              <div className="inline-flex rounded-lg bg-muted p-0.5 text-xs">
                {(
                  [
                    ["all", "全部"],
                    ["active", "进行中"],
                    ["paused", "已暂停"],
                  ] as const
                ).map(([k, lbl]) => (
                  <button
                    key={k}
                    type="button"
                    onClick={() => setCtFilter(k)}
                    className={
                      ctFilter === k
                        ? "rounded-md bg-card px-2.5 py-1 font-medium text-foreground shadow-xs cursor-pointer"
                        : "rounded-md px-2.5 py-1 text-muted-foreground hover:text-foreground cursor-pointer"
                    }
                  >
                    {lbl}
                  </button>
                ))}
              </div>
            </CardHeader>
            <CardContent className="flex flex-col gap-4">
              <form
                onSubmit={addCustomTask}
                className="rounded-lg border border-border bg-muted/25 p-4 flex flex-col gap-3"
              >
                <div className="flex flex-col gap-1.5">
                  <Label htmlFor="ct-title">任务内容</Label>
                  <Input
                    id="ct-title"
                    value={ctTitle}
                    onChange={(e) => setCtTitle(e.target.value)}
                    placeholder="例如：课外阅读 20 分钟 / 口算 1 页 / 练琴 15 分钟"
                    required
                  />
                </div>
                <div className="flex flex-wrap items-center justify-between gap-3">
                  <div className="flex flex-wrap items-center gap-2">
                    <span className="text-xs font-medium text-muted-foreground">执行频率：</span>
                    <div className="inline-flex rounded-lg border border-border bg-card p-0.5 text-xs">
                      {(
                        [
                          ["once", "仅今天（单次）"],
                          ["daily", "每天（周期）"],
                          ["weekdays", "工作日（周期）"],
                        ] as const
                      ).map(([val, lbl]) => (
                        <button
                          key={val}
                          type="button"
                          onClick={() => setCtCadence(val)}
                          className={
                            ctCadence === val
                              ? "rounded-md bg-primary px-3 py-1.5 font-medium text-primary-foreground shadow-xs cursor-pointer"
                              : "rounded-md px-3 py-1.5 text-muted-foreground hover:text-foreground cursor-pointer"
                          }
                        >
                          {lbl}
                        </button>
                      ))}
                    </div>
                  </div>
                  <Button type="submit">
                    <Plus className="size-4" />
                    添加任务
                  </Button>
                </div>
              </form>

              <div className="flex flex-col gap-2">
                {customTasks.filter((ct) =>
                  ctFilter === "all" ? true : ct.status === ctFilter
                ).length === 0 ? (
                  <p className="text-xs text-muted-foreground py-3">暂无匹配的自定义任务</p>
                ) : (
                  customTasks
                    .filter((ct) => (ctFilter === "all" ? true : ct.status === ctFilter))
                    .map((ct) => {
                      const label =
                        ct.cadence === "once"
                          ? "单次"
                          : ct.cadence === "weekdays"
                          ? "工作日"
                          : "每天";
                      return (
                        <div
                          key={ct.id}
                          className="flex items-center justify-between gap-3 rounded-lg border border-border px-3.5 py-2.5"
                        >
                          <div className="flex items-center gap-2.5 min-w-0">
                            <Badge variant={ct.cadence === "once" ? "outline" : "accent"}>
                              {label}
                            </Badge>
                            <span className="text-sm font-medium truncate">{ct.title}</span>
                            {ct.cadence !== "once" && ct.streak_days > 0 && (
                              <span className="text-xs text-muted-foreground shrink-0">
                                连续 {ct.streak_days} 天
                              </span>
                            )}
                          </div>
                          <div className="flex items-center gap-2 shrink-0">
                            <Switch
                              checked={ct.status === "active"}
                              onCheckedChange={(v) => toggleCustomTaskStatus(ct, v)}
                            />
                            <Button
                              variant="ghost"
                              size="icon"
                              className="size-8 text-muted-foreground hover:text-destructive"
                              onClick={() => deleteCustomTask(ct.id)}
                            >
                              <Trash2 className="size-4" />
                            </Button>
                          </div>
                        </div>
                      );
                    })
                )}
              </div>
            </CardContent>
          </Card>

          <TimetableGrid
            schedule={timetable}
            ocrLoading={ocrLoading}
            saving={savingTimetable}
            onChange={setTimetable}
            onSave={saveTimetable}
            onUploadPhoto={handleTimetablePhoto}
          />

          <Card>
            <CardHeader>
              <CardTitle className="flex items-center gap-1.5">
                <Bell className="size-4 text-primary" />
                定时提醒（钉钉 + Mosaico 双通道）
              </CardTitle>
              <CardDescription>例如接送放学、练琴、整理书包、睡前阅读</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-4">
              <form onSubmit={addRoutine} className="flex flex-wrap items-end gap-3">
                <div className="flex flex-col gap-1.5 flex-1 min-w-[180px]">
                  <Label htmlFor="r-title">提醒事项</Label>
                  <Input
                    id="r-title"
                    value={rTitle}
                    onChange={(e) => setRTitle(e.target.value)}
                    placeholder="例如：下午接放学 / 收拾书包"
                    required
                  />
                </div>
                <div className="flex flex-col gap-1.5 w-28">
                  <Label htmlFor="r-time">时间</Label>
                  <Input
                    id="r-time"
                    type="time"
                    value={rTime}
                    onChange={(e) => setRTime(e.target.value)}
                  />
                </div>
                <div className="flex items-center gap-3 pb-2">
                  <label className="flex items-center gap-1.5 text-xs cursor-pointer">
                    <Switch checked={rDingtalk} onCheckedChange={setRDingtalk} />
                    钉钉
                  </label>
                  <label className="flex items-center gap-1.5 text-xs cursor-pointer">
                    <Switch checked={rMosaico} onCheckedChange={setRMosaico} />
                    Mosaico 播报
                  </label>
                </div>
                <Button type="submit" size="sm">
                  <Plus className="size-3.5" />
                  添加提醒
                </Button>
              </form>

              <Separator />

              <div className="flex flex-col gap-2">
                {routines.length === 0 ? (
                  <p className="text-xs text-muted-foreground py-3">暂未设置定时提醒</p>
                ) : (
                  routines.map((r) => (
                    <div
                      key={r.id}
                      className="flex items-center justify-between gap-3 rounded-lg border border-border px-3.5 py-2.5"
                    >
                      <div className="flex items-center gap-3 min-w-0">
                        <Badge variant="accent" className="tabular-nums">
                          {r.time_hhmm}
                        </Badge>
                        <div className="flex flex-col min-w-0">
                          <span className="text-sm font-medium truncate">{r.title}</span>
                          <span className="text-[11px] text-muted-foreground">
                            {r.notify_dingtalk ? "钉钉通知" : ""}
                            {r.notify_dingtalk && r.notify_mosaico ? " · " : ""}
                            {r.notify_mosaico ? "Mosaico 语音播报" : ""}
                          </span>
                        </div>
                      </div>
                      <div className="flex items-center gap-2 shrink-0">
                        <Switch
                          checked={r.enabled}
                          onCheckedChange={(v) => toggleRoutine(r, v)}
                        />
                        <Button
                          variant="ghost"
                          size="icon"
                          className="size-8 text-muted-foreground hover:text-destructive"
                          onClick={() => deleteRoutine(r.id)}
                        >
                          <Trash2 className="size-4" />
                        </Button>
                      </div>
                    </div>
                  ))
                )}
              </div>
            </CardContent>
          </Card>
        </TabsContent>

        {/* Sub-tab 3: Devices & DingTalk (Full Parity) */}
        <TabsContent value="devices" className="flex flex-col gap-4">
          <Card>
            <CardHeader>
              <CardTitle className="flex items-center gap-1.5">
                <Cpu className="size-4 text-primary" />
                Mosaico 桌宠设备绑定
              </CardTitle>
              <CardDescription>输入 Mosaico 屏幕显示的 6 位配对码即可绑定到当前家庭</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-4">
              <form onSubmit={claimDevice} className="flex gap-2 max-w-md">
                <Input
                  value={pairCode}
                  onChange={(e) => setPairCode(e.target.value)}
                  placeholder="例如：482910"
                />
                <Button type="submit" disabled={claiming}>
                  {claiming ? "绑定中..." : "立即绑定"}
                </Button>
              </form>
              {devices.length > 0 && (
                <div className="flex flex-col gap-2">
                  <span className="text-xs font-medium text-muted-foreground">已绑定设备</span>
                  {devices.map((d) => (
                    <div
                      key={d.id}
                      className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-border px-3.5 py-2.5 text-xs"
                    >
                      <div className="flex flex-wrap items-center gap-2 min-w-0">
                        {d.online ? (
                          <Badge variant="success">在线</Badge>
                        ) : (
                          <Badge variant="outline">已绑定（离线）</Badge>
                        )}
                        <span className="font-mono break-all">{d.hardware_uid || d.id}</span>
                        {d.firmware_version && (
                          <span className="text-muted-foreground">v{d.firmware_version}</span>
                        )}
                      </div>
                      <div className="flex flex-wrap items-center gap-2 shrink-0">
                        {students.length > 0 && (
                          <Select
                            value={d.active_student_id || ""}
                            disabled={switchingDeviceId === d.id}
                            onValueChange={(val) => void switchDeviceStudent(d.id, val)}
                          >
                            <SelectTrigger className="w-[132px] h-8 text-xs">
                              <SelectValue placeholder="当前孩子" />
                            </SelectTrigger>
                            <SelectContent>
                              <SelectGroup>
                                {students.map((s) => {
                                  const sid = getStudentId(s);
                                  return (
                                    <SelectItem key={sid} value={sid}>
                                      {s.name}
                                    </SelectItem>
                                  );
                                })}
                              </SelectGroup>
                            </SelectContent>
                          </Select>
                        )}
                        <Button
                          variant="ghost"
                          size="sm"
                          className="text-muted-foreground hover:text-destructive"
                          onClick={() => revokeDevice(d.id)}
                        >
                          解绑
                        </Button>
                      </div>
                    </div>
                  ))}
                </div>
              )}
            </CardContent>
          </Card>

          <Card>
            <CardHeader className="flex-row items-center justify-between space-y-0">
              <div className="flex flex-col gap-1">
                <CardTitle className="flex items-center gap-2">
                  钉钉集成配置（家校本 / 班级群 / 家庭私群）
                  <Badge variant="secondary" className="font-normal">
                    家庭共享配置
                  </Badge>
                </CardTitle>
                <CardDescription>
                  全家共用同一套钉钉机器人与家校本同步通道，系统按多孩分流规则自动路由给「{student?.name || "对应孩子"}」
                </CardDescription>
              </div>
              <Button variant="ghost" size="sm" onClick={loadWebhookConfig}>
                <RefreshCw className="size-3.5" />
                刷新配置
              </Button>
            </CardHeader>
            <CardContent className="flex flex-col gap-4">
              <form onSubmit={saveWebhook} className="flex flex-col gap-4">
                <div className="grid grid-cols-1 sm:grid-cols-2 gap-4">
                  <div className="flex flex-col gap-1.5">
                    <Label htmlFor="dt-appid">钉钉机器人 AppId / AppKey</Label>
                    <Input
                      id="dt-appid"
                      value={dtAppId}
                      onChange={(e) => setDtAppId(e.target.value)}
                      placeholder="例如：dingxxxxxxxxxxxx"
                    />
                  </div>
                  <div className="flex flex-col gap-1.5">
                    <Label htmlFor="dt-secret">钉钉机器人 AppSecret</Label>
                    <div className="relative">
                      <Input
                        id="dt-secret"
                        type={showDtSecret ? "text" : "password"}
                        value={dtAppSecret}
                        onChange={(e) => setDtAppSecret(e.target.value)}
                        placeholder={
                          dtSecretConfigured
                            ? "已配置（留空保持不变）"
                            : "输入 AppSecret（留空保持不变）"
                        }
                        className="pr-10"
                      />
                      <button
                        type="button"
                        onClick={() => setShowDtSecret((v) => !v)}
                        className="absolute right-1.5 top-1/2 -translate-y-1/2 size-7 rounded-md flex items-center justify-center text-muted-foreground hover:text-foreground cursor-pointer"
                        aria-label="切换显示 AppSecret"
                      >
                        {showDtSecret ? <EyeOff className="size-4" /> : <Eye className="size-4" />}
                      </button>
                    </div>
                  </div>
                </div>

                <Separator />

                {/* Class Groups / 家校本 / 工作通知 Sync Sources */}
                <div className="flex flex-col gap-3">
                  <div className="flex items-center justify-between gap-2">
                    <div className="flex flex-col gap-0.5">
                      <Label>钉钉同步会话（家校本 / 工作通知 / 班群）</Label>
                      <span className="text-xs text-muted-foreground">
                        支持为每个孩子绑定专属班群，或绑定共享家校本群按学生关键词自动分流
                      </span>
                    </div>
                    <Button type="button" variant="outline" size="sm" onClick={addClassGroupRow}>
                      <Plus className="size-3.5" />
                      添加同步会话
                    </Button>
                  </div>

                  {classGroups.length === 0 ? (
                    <div className="rounded-lg border border-dashed border-border py-5 text-center text-xs text-muted-foreground">
                      暂未配置同步会话，点击右上角「添加同步会话」填写班级群或家校本会话 ID
                    </div>
                  ) : (
                    <div className="flex flex-col gap-3">
                      {classGroups.map((grp, idx) => (
                        <div
                          key={idx}
                          className="rounded-lg border border-border bg-muted/20 p-3.5 flex flex-col gap-3"
                        >
                          <div className="grid grid-cols-1 sm:grid-cols-[160px_1fr_auto] gap-2.5 items-end">
                            <div className="flex flex-col gap-1">
                              <Label>默认归属孩子</Label>
                              <Select
                                value={grp.student_id}
                                onValueChange={(val) =>
                                  setClassGroups((prev) =>
                                    prev.map((row, i) =>
                                      i === idx ? { ...row, student_id: val } : row
                                    )
                                  )
                                }
                              >
                                <SelectTrigger>
                                  <SelectValue placeholder="选择孩子" />
                                </SelectTrigger>
                                <SelectContent>
                                  <SelectGroup>
                                    {students.map((s) => {
                                      const sid = getStudentId(s);
                                      return (
                                        <SelectItem key={sid} value={sid}>
                                          {s.name}
                                        </SelectItem>
                                      );
                                    })}
                                  </SelectGroup>
                                </SelectContent>
                              </Select>
                            </div>
                            <div className="flex flex-col gap-1">
                              <Label>会话 ID（conversation_id）</Label>
                              <Input
                                value={grp.conversation_id}
                                onChange={(e) =>
                                  setClassGroups((prev) =>
                                    prev.map((row, i) =>
                                      i === idx ? { ...row, conversation_id: e.target.value } : row
                                    )
                                  )
                                }
                                placeholder="如：cidxxxxxxxxxx=="
                                className="font-mono text-xs"
                              />
                            </div>
                            <Button
                              type="button"
                              variant="ghost"
                              size="icon"
                              className="text-muted-foreground hover:text-destructive"
                              onClick={() =>
                                setClassGroups((prev) => prev.filter((_, i) => i !== idx))
                              }
                              title="删除此同步会话"
                            >
                              <Trash2 className="size-4" />
                            </Button>
                          </div>
                          <div className="flex flex-col gap-1">
                            <Label className="text-muted-foreground font-normal">
                              老师学科映射（可选，如：王老师=数学, 李老师=语文）
                            </Label>
                            <Input
                              defaultValue={teachersToText(grp.teachers)}
                              onBlur={(e) =>
                                setClassGroups((prev) =>
                                  prev.map((row, i) =>
                                    i === idx
                                      ? { ...row, teachers: textToTeachers(e.target.value) }
                                      : row
                                  )
                                )
                              }
                              placeholder="留空则由 AI 自动识别学科（家校本/工作通知无需填写）"
                            />
                          </div>
                          {grp.student_rules && Object.keys(grp.student_rules).length > 0 && (
                            <div className="flex flex-wrap items-center gap-1.5 text-[11px] text-muted-foreground">
                              <span>多孩分流规则：</span>
                              {Object.entries(grp.student_rules).map(([sid, keywords]) => (
                                <Badge key={sid} variant="outline">
                                  {studentNameById(sid)}：{keywords.join(" / ")}
                                </Badge>
                              ))}
                            </div>
                          )}
                        </div>
                      ))}
                    </div>
                  )}
                </div>

                <Separator />

                <div className="grid grid-cols-1 sm:grid-cols-2 gap-4">
                  <div className="flex flex-col gap-1.5">
                    <Label htmlFor="q-start">静默开始（家庭时间）</Label>
                    <Input
                      id="q-start"
                      type="time"
                      value={quietStart}
                      onChange={(e) => setQuietStart(e.target.value)}
                    />
                  </div>
                  <div className="flex flex-col gap-1.5">
                    <Label htmlFor="q-end">静默结束（家庭时间）</Label>
                    <Input
                      id="q-end"
                      type="time"
                      value={quietEnd}
                      onChange={(e) => setQuietEnd(e.target.value)}
                    />
                  </div>
                </div>

                <div className="flex flex-col gap-1.5">
                  <Label htmlFor="dt-webhook">家庭私群 Webhook URL</Label>
                  <Input
                    id="dt-webhook"
                    value={webhookUrl}
                    onChange={(e) => setWebhookUrl(e.target.value)}
                    placeholder="https://oapi.dingtalk.com/robot/send?access_token=..."
                  />
                </div>

                <div className="flex flex-wrap gap-2">
                  <Button type="submit" size="sm" disabled={savingDt}>
                    <Save className="size-3.5" />
                    {savingDt ? "保存中..." : "保存配置"}
                  </Button>
                  <Button
                    type="button"
                    variant="outline"
                    size="sm"
                    onClick={syncDwsNow}
                    disabled={syncingDws}
                  >
                    <RefreshCw className={syncingDws ? "size-3.5 animate-spin" : "size-3.5"} />
                    {syncingDws ? "同步中..." : "立即同步钉钉"}
                  </Button>
                  <Button type="button" variant="outline" size="sm" onClick={testWebhook}>
                    <Send className="size-3.5" />
                    测试提醒
                  </Button>
                </div>
              </form>

              {dwsSyncBanner && (
                <div
                  role="status"
                  className={
                    dwsSyncBanner.tone === "error"
                      ? "rounded-lg border border-red-200 bg-red-50 px-3.5 py-2 text-xs text-destructive flex items-center justify-between gap-2"
                      : dwsSyncBanner.tone === "warning"
                        ? "rounded-lg border border-amber-200 bg-amber-50 px-3.5 py-2 text-xs text-amber-900 flex items-center justify-between gap-2"
                        : "rounded-lg border border-blue-200 bg-accent/60 px-3.5 py-2 text-xs text-accent-foreground flex items-center justify-between gap-2"
                  }
                >
                  <span>{dwsSyncBanner.text}</span>
                  {dwsSyncBanner.at && (
                    <span className="opacity-75 shrink-0">{formatLocalTime(dwsSyncBanner.at)}</span>
                  )}
                </div>
              )}

              {/* Sync source status summary */}
              {syncSources.length > 0 && (
                <div className="flex flex-col gap-1.5">
                  {syncSources.map((src, i) => (
                    <div
                      key={i}
                      className="rounded-lg border border-border bg-muted/30 px-3 py-2 flex flex-wrap items-center justify-between gap-2 text-xs"
                    >
                      <div className="flex items-center gap-2 min-w-0">
                        <span
                          className={
                            src.status === "failed"
                              ? "size-2 rounded-full bg-destructive shrink-0"
                              : "size-2 rounded-full bg-emerald-500 shrink-0"
                          }
                        />
                        <span className="font-medium">{studentNameById(src.student_id)}</span>
                        <span className="font-mono text-muted-foreground truncate max-w-[200px]">
                          {src.conversation_id}
                        </span>
                        <Badge variant="outline">{src.status || "已配置"}</Badge>
                      </div>
                      <span className="text-muted-foreground">
                        上次成功：{formatLocalTime(src.last_success_at)}
                      </span>
                    </div>
                  ))}
                </div>
              )}

              {/* Only the single latest alert row */}
              {latestAlert && (
                <div className="rounded-lg border border-border bg-muted/40 px-3.5 py-2.5 flex flex-wrap items-center justify-between gap-2 text-xs">
                  <div className="flex items-center gap-2 min-w-0">
                    <Badge variant={latestAlert.status === "sent" ? "success" : "outline"}>
                      {webhookStatusLabel(latestAlert.status)}
                    </Badge>
                    <span className="truncate">{latestAlert.summary}</span>
                  </div>
                  <span className="text-muted-foreground shrink-0">
                    {formatLocalTime(latestAlert.created_at)}
                  </span>
                </div>
              )}
            </CardContent>
          </Card>
        </TabsContent>

        {/* Sub-tab 4: Pet House */}
        <TabsContent value="pet">
          <PetHousePanel
            studentId={studentId}
            studentName={student?.name || "孩子"}
            onToast={onToast}
          />
        </TabsContent>

        {/* Sub-tab 5: Backend & Migration */}
        <TabsContent value="backend" className="flex flex-col gap-4">
          <Card>
            <CardHeader>
              <CardTitle className="flex items-center gap-1.5">
                <Cloud className="size-4 text-primary" />
                当前后端运行模式
              </CardTitle>
              <CardDescription>支持本地 WorkBuddy 免费试用与云端 SaaS 无缝双向迁移</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-wrap gap-2">
              <Badge variant="accent">模式：{caps?.profile || "local"}</Badge>
              <Badge variant="outline">LLM：{caps?.llm_provider || "未配置"}</Badge>
              <Badge variant="outline">语音：{caps?.voice_provider || "local"}</Badge>
              <Badge variant="outline">
                云端 ASR/TTS：{caps?.cloud_asr_enabled || caps?.cloud_tts_enabled ? "已开启" : "本地降级"}
              </Badge>
              {caps?.mcp_enabled && <Badge variant="success">WorkBuddy MCP 已就绪</Badge>}
            </CardContent>
          </Card>

          <Card>
            <CardHeader>
              <CardTitle>家庭数据双向迁移</CardTitle>
              <CardDescription>
                导出不含密钥与登录态的学生档案、作业、历史日历、成长记录、自定义任务、复习队列、长期记忆、技能配置与桌宠进度。课表、定时提醒、单元卷、听写会话与原提交照片暂不随包迁移，迁移后需重新绑定设备。
              </CardDescription>
            </CardHeader>
            <CardContent className="flex flex-wrap gap-3">
              <Button variant="outline" size="sm" onClick={exportBundle}>
                <Download className="size-3.5" />
                导出家庭迁移包 (.json)
              </Button>
              <label className="inline-flex">
                <input
                  type="file"
                  accept="application/json"
                  className="hidden"
                  disabled={importing}
                  onChange={(e) => {
                    const f = e.target.files?.[0];
                    if (f) importBundle(f);
                    e.target.value = "";
                  }}
                />
                <Button type="button" variant="secondary" size="sm" asChild>
                  <span>
                    <Upload className="size-3.5" />
                    {importing ? "导入中..." : "导入家庭迁移包"}
                  </span>
                </Button>
              </label>
            </CardContent>
          </Card>
        </TabsContent>
      </Tabs>

      {/* Add Student Dialog */}
      <Dialog open={addStudentOpen} onOpenChange={setAddStudentOpen}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>添加孩子档案</DialogTitle>
            <DialogDescription>支持多孩家庭独立管理作业、技能与 Mosaico 桌宠。</DialogDescription>
          </DialogHeader>
          <form onSubmit={handleAddStudent} className="flex flex-col gap-4">
            <div className="flex flex-col gap-1.5">
              <Label htmlFor="new-stu-name">姓名 / 昵称</Label>
              <Input
                id="new-stu-name"
                value={newStuName}
                onChange={(e) => setNewStuName(e.target.value)}
                placeholder="例如：然然"
                required
              />
            </div>
            <div className="flex flex-col gap-1.5">
              <Label>年级</Label>
              <Select value={newStuGrade} onValueChange={setNewStuGrade}>
                <SelectTrigger>
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectGroup>
                    {[1, 2, 3, 4, 5, 6].map((g) => (
                      <SelectItem key={g} value={String(g)}>
                        {g} 年级
                      </SelectItem>
                    ))}
                  </SelectGroup>
                </SelectContent>
              </Select>
            </div>
            <div className="flex justify-end gap-2">
              <Button type="button" variant="outline" onClick={() => setAddStudentOpen(false)}>
                取消
              </Button>
              <Button type="submit">创建档案</Button>
            </div>
          </form>
        </DialogContent>
      </Dialog>
    </div>
  );
}
