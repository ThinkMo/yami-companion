import { useEffect, useState } from "react";
import {
  Bell,
  Cloud,
  Cpu,
  Download,
  Plus,
  RefreshCw,
  Save,
  Send,
  Trash2,
  Upload,
  UserPlus,
} from "lucide-react";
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
import { apiFetch, type RoutineItem, type Student } from "@/lib/api";

interface SettingsViewProps {
  student: Student | null;
  students: Student[];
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

interface CatalogSubject {
  key: string;
  label: string;
  versions: string[];
}

interface WebhookConfig {
  dingtalk_webhook_url?: string;
  quiet_hours_start?: string;
  quiet_hours_end?: string;
  dws_sources?: Array<{
    student_id?: string;
    student_name?: string;
    conversation_id?: string;
    last_status?: string;
    last_received_at?: string;
    last_success_at?: string;
  }>;
  recent_alerts?: Array<{
    status?: string;
    summary?: string;
    created_at?: string;
  }>;
}

interface CapabilitiesInfo {
  profile?: string;
  llm_provider?: string;
  vision_provider?: string;
  voice_provider?: string;
  migration_supported?: boolean;
}

export function SettingsView({
  student,
  onRefreshStudents,
  onToast,
}: SettingsViewProps) {
  // Sub-tab 1: Profile
  const [name, setName] = useState(student?.name || "");
  const [grade, setGrade] = useState(String(student?.grade || 4));
  const [subBooks, setSubBooks] = useState<Record<string, string>>(
    student?.subject_textbooks || {}
  );
  const [voiceprint, setVoiceprint] = useState(student?.voiceprint_consent ?? true);
  const [cameraConsent, setCameraConsent] = useState(student?.camera_consent ?? true);
  const [catalog, setCatalog] = useState<CatalogSubject[]>([]);
  const [savingProfile, setSavingProfile] = useState(false);

  // Add student dialog
  const [addStudentOpen, setAddStudentOpen] = useState(false);
  const [newStuName, setNewStuName] = useState("");
  const [newStuGrade, setNewStuGrade] = useState("4");

  // Sub-tab 2: Timetable & Routines
  const [timetable, setTimetable] = useState<Record<string, string>>({
    "1": "",
    "2": "",
    "3": "",
    "4": "",
    "5": "",
  });
  const [routines, setRoutines] = useState<RoutineItem[]>([]);
  const [rTitle, setRTitle] = useState("");
  const [rTime, setRTime] = useState("17:10");
  const [rDingtalk, setRDingtalk] = useState(true);
  const [rMosaico, setRMosaico] = useState(true);

  // Sub-tab 3: Devices & DingTalk
  const [pairCode, setPairCode] = useState("");
  const [claiming, setClaiming] = useState(false);
  const [webhookUrl, setWebhookUrl] = useState("");
  const [webhookMeta, setWebhookMeta] = useState<WebhookConfig | null>(null);
  const [syncingDws, setSyncingDws] = useState(false);

  // Sub-tab 4: Backend & Migration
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

  useEffect(() => {
    apiFetch<{ subjects: CatalogSubject[] }>(`/v1/guardian/catalog/textbooks?grade=${grade}`)
      .then((res) => setCatalog(res.subjects || []))
      .catch(() => {});
  }, [grade]);

  useEffect(() => {
    if (!student) return;
    apiFetch<{ schedule?: Record<string, string[]> }>(
      `/v1/guardian/students/${student.id}/timetable`
    )
      .then((res) => {
        const sc = res.schedule || {};
        const next: Record<string, string> = {};
        for (const w of WEEKDAYS) {
          next[w.key] = (sc[w.key] || []).join("、");
        }
        setTimetable(next);
      })
      .catch(() => {});

    apiFetch<RoutineItem[]>("/v1/guardian/routines")
      .then((rows) => setRoutines(Array.isArray(rows) ? rows : []))
      .catch(() => {});

    apiFetch<WebhookConfig>("/v1/guardian/family/webhook")
      .then((w) => {
        setWebhookMeta(w);
        setWebhookUrl(w.dingtalk_webhook_url || "");
      })
      .catch(() => {});

    apiFetch<CapabilitiesInfo>("/v1/capabilities")
      .then((c) => setCaps(c))
      .catch(() => {});
  }, [student]);

  async function saveProfile(e: React.FormEvent) {
    e.preventDefault();
    if (!student) return;
    setSavingProfile(true);
    try {
      await apiFetch(`/v1/guardian/students/${student.id}/settings`, {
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

  async function saveTimetable(e: React.FormEvent) {
    e.preventDefault();
    if (!student) return;
    const schedule: Record<string, string[]> = {};
    for (const w of WEEKDAYS) {
      schedule[w.key] = (timetable[w.key] || "")
        .split(/[,，、\s]+/)
        .map((s) => s.trim())
        .filter(Boolean);
    }
    try {
      await apiFetch(`/v1/guardian/students/${student.id}/timetable`, {
        method: "PUT",
        body: JSON.stringify({ schedule }),
      });
      onToast("每周课表已保存");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "课表保存失败", "err");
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
          student_id: student?.id || null,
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
    } catch (err) {
      onToast(err instanceof Error ? err.message : "绑定失败", "err");
    } finally {
      setClaiming(false);
    }
  }

  async function saveWebhook(e: React.FormEvent) {
    e.preventDefault();
    try {
      const updated = await apiFetch<WebhookConfig>("/v1/guardian/family/webhook", {
        method: "PATCH",
        body: JSON.stringify({ dingtalk_webhook_url: webhookUrl.trim() }),
      });
      setWebhookMeta(updated);
      onToast("钉钉配置已保存");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "保存失败", "err");
    }
  }

  async function testWebhook() {
    try {
      await apiFetch("/v1/guardian/family/webhook/test", { method: "POST" });
      onToast("已发送测试消息到家庭钉钉群");
      const w = await apiFetch<WebhookConfig>("/v1/guardian/family/webhook");
      setWebhookMeta(w);
    } catch (err) {
      onToast(err instanceof Error ? err.message : "测试失败", "err");
    }
  }

  async function syncDwsNow() {
    setSyncingDws(true);
    try {
      await apiFetch("/v1/guardian/family/dingtalk/dws-sync", { method: "POST" });
      onToast("钉钉同步完成");
      const w = await apiFetch<WebhookConfig>("/v1/guardian/family/webhook");
      setWebhookMeta(w);
    } catch (err) {
      onToast(err instanceof Error ? err.message : "同步失败", "err");
    } finally {
      setSyncingDws(false);
    }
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

  // Only keep the single latest alert/sync status row (per user feedback)
  const latestAlert = webhookMeta?.recent_alerts?.[0];
  const latestSource = webhookMeta?.dws_sources?.[0];

  return (
    <div className="flex flex-col gap-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-col gap-1">
          <h1 className="text-xl font-semibold tracking-tight">设置</h1>
          <p className="text-xs text-muted-foreground">
            管理孩子档案、每周课表与定时提醒、Mosaico 与钉钉通道及家庭数据迁移
          </p>
        </div>
        <Button variant="outline" size="sm" onClick={() => setAddStudentOpen(true)}>
          <UserPlus className="size-3.5" />
          添加孩子
        </Button>
      </div>

      <Tabs defaultValue="profile" className="w-full">
        <TabsList className="flex-wrap h-auto">
          <TabsTrigger value="profile">孩子档案</TabsTrigger>
          <TabsTrigger value="schedule">课表与定时提醒</TabsTrigger>
          <TabsTrigger value="devices">设备与钉钉</TabsTrigger>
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
                      <Label>声纹识别</Label>
                      <span className="text-xs text-muted-foreground">
                        多孩家庭自动识别当前说话的孩子
                      </span>
                    </div>
                    <Switch checked={voiceprint} onCheckedChange={setVoiceprint} />
                  </div>
                  <div className="flex items-center justify-between gap-4">
                    <div className="flex flex-col gap-0.5">
                      <Label>摄像头按需授权</Label>
                      <span className="text-xs text-muted-foreground">
                        仅用于「帮我看这道题」启发讲解与书桌查看，不用于作业留证
                      </span>
                    </div>
                    <Switch checked={cameraConsent} onCheckedChange={setCameraConsent} />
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

        {/* Sub-tab 2: Timetable & Routines */}
        <TabsContent value="schedule" className="flex flex-col gap-4">
          <Card>
            <CardHeader>
              <CardTitle>每周课表</CardTitle>
              <CardDescription>
                按天填写课程（用顿号或空格分隔），将在「今日」页顶部展示并与当日作业联动
              </CardDescription>
            </CardHeader>
            <CardContent>
              <form onSubmit={saveTimetable} className="flex flex-col gap-3">
                {WEEKDAYS.map((w) => (
                  <div key={w.key} className="grid grid-cols-[56px_1fr] items-center gap-3">
                    <Label>{w.label}</Label>
                    <Input
                      value={timetable[w.key] || ""}
                      onChange={(e) =>
                        setTimetable((prev) => ({ ...prev, [w.key]: e.target.value }))
                      }
                      placeholder="例如：语文、数学、英语、体育"
                    />
                  </div>
                ))}
                <div className="flex justify-end pt-2">
                  <Button type="submit" size="sm">
                    <Save className="size-3.5" />
                    保存课表
                  </Button>
                </div>
              </form>
            </CardContent>
          </Card>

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

        {/* Sub-tab 3: Devices & DingTalk */}
        <TabsContent value="devices" className="flex flex-col gap-4">
          <Card>
            <CardHeader>
              <CardTitle className="flex items-center gap-1.5">
                <Cpu className="size-4 text-primary" />
                Mosaico 桌宠设备绑定
              </CardTitle>
              <CardDescription>输入 Mosaico 屏幕显示的 6 位配对码即可绑定到当前家庭</CardDescription>
            </CardHeader>
            <CardContent>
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
            </CardContent>
          </Card>

          <Card>
            <CardHeader>
              <CardTitle>钉钉通道与同步状态</CardTitle>
              <CardDescription>配置家庭私群 Webhook 与班级群同步</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-4">
              <form onSubmit={saveWebhook} className="flex flex-col gap-3">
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
                  <Button type="submit" size="sm">
                    <Save className="size-3.5" />
                    保存配置
                  </Button>
                  <Button type="button" variant="outline" size="sm" onClick={syncDwsNow} disabled={syncingDws}>
                    <RefreshCw className={syncingDws ? "size-3.5 animate-spin" : "size-3.5"} />
                    立即同步钉钉
                  </Button>
                  <Button type="button" variant="outline" size="sm" onClick={testWebhook}>
                    <Send className="size-3.5" />
                    测试提醒
                  </Button>
                </div>
              </form>

              {/* Single clean latest status row (no messy log history) */}
              {(latestSource || latestAlert) && (
                <div className="rounded-lg border border-border bg-muted/40 px-3.5 py-2.5 flex flex-wrap items-center justify-between gap-2 text-xs">
                  <div className="flex items-center gap-2 min-w-0">
                    <span
                      className={
                        latestAlert?.status === "failed"
                          ? "size-2 rounded-full bg-destructive shrink-0"
                          : "size-2 rounded-full bg-emerald-500 shrink-0"
                      }
                    />
                    <span className="truncate">
                      {latestAlert?.summary ||
                        `${latestSource?.student_name || "班级群"} · ${latestSource?.last_status || "同步正常"}`}
                    </span>
                  </div>
                  <span className="text-muted-foreground shrink-0">
                    {latestAlert?.created_at || latestSource?.last_success_at || "最近状态"}
                  </span>
                </div>
              )}
            </CardContent>
          </Card>
        </TabsContent>

        {/* Sub-tab 4: Backend & Migration */}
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
              <Badge variant="outline">LLM：{caps?.llm_provider || "已配置"}</Badge>
              <Badge variant="outline">视觉：{caps?.vision_provider || "已配置"}</Badge>
              <Badge variant="outline">语音：{caps?.voice_provider || "已配置"}</Badge>
            </CardContent>
          </Card>

          <Card>
            <CardHeader>
              <CardTitle>家庭数据双向迁移</CardTitle>
              <CardDescription>
                导出不包含密钥与登录态的完整学习档案、课表、单元学情与桌宠进度，随时在本地与云端之间无损迁移。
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
