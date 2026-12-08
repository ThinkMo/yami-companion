import { useCallback, useEffect, useMemo, useState } from "react";
import {
  ArrowRight,
  BookOpen,
  Calendar as CalendarIcon,
  Check,
  CheckCircle2,
  ChevronLeft,
  ChevronRight,
  Clock,
  Coins,
  Plus,
  RefreshCw,
  RotateCcw,
  Sparkles,
  Trash2,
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
import { Textarea } from "@/components/ui/textarea";
import {
  apiFetch,
  type AssignmentItem,
  type CustomTaskItem,
  type GrowthAnalytics,
  type PetSummary,
  type TodayResponse,
} from "@/lib/api";
import { useGuardianData } from "@/lib/useGuardianData";
import { cn } from "@/lib/utils";

interface TodayViewProps {
  studentId: string;
  today: TodayResponse | null;
  customTasks: CustomTaskItem[];
  pet: PetSummary | null;
  selectedDate: string;
  loading: boolean;
  onSelectDate: (date: string) => void;
  onRefresh: () => Promise<void>;
  onToast: (msg: string, tone?: "ok" | "err") => void;
}

const SUBJECTS = ["数学", "语文", "英语", "科学", "其他"];
const SUBMISSION_LABELS: Record<string, string> = {
  pending: "待提交",
  not_yet: "尚未提交",
  child_said_done: "孩子说已交",
  photo: "已拍照留证",
  needs_parent: "需要家长帮交",
  parent_confirmed: "家长已确认提交",
};

function todayIsoLocal(): string {
  const d = new Date();
  const y = d.getFullYear();
  const m = String(d.getMonth() + 1).padStart(2, "0");
  const day = String(d.getDate()).padStart(2, "0");
  return `${y}-${m}-${day}`;
}

export function TodayView({
  studentId,
  today,
  customTasks,
  pet,
  selectedDate,
  loading,
  onSelectDate,
  onRefresh,
  onToast,
}: TodayViewProps) {
  const [addOpen, setAddOpen] = useState(false);
  const [newSubject, setNewSubject] = useState("数学");
  const [newContent, setNewContent] = useState("");
  const [newPageRef, setNewPageRef] = useState("");
  const [saving, setSaving] = useState(false);
  const [clarifying, setClarifying] = useState<AssignmentItem | null>(null);

  const [customTitle, setCustomTitle] = useState("");
  const [customCadence, setCustomCadence] = useState<"once" | "daily" | "weekdays">("once");

  const todayStr = today?.today_date || todayIsoLocal();
  const activeDate = selectedDate || today?.selected_date || todayStr;
  const [calMonth, setCalMonth] = useState(() => {
    const parts = activeDate.split("-").map(Number);
    return { y: parts[0] || new Date().getFullYear(), m: (parts[1] || 1) - 1 };
  });

  useEffect(() => {
    if (!activeDate) return;
    const parts = activeDate.split("-").map(Number);
    if (parts.length === 3 && parts[0] && parts[1]) {
      setCalMonth((prev) =>
        prev.y === parts[0] && prev.m === parts[1] - 1
          ? prev
          : { y: parts[0], m: parts[1] - 1 }
      );
    }
  }, [activeDate]);

  const calendarMonth = `${calMonth.y}-${String(calMonth.m + 1).padStart(2, "0")}`;
  const loadCalendar = useCallback(async (signal: AbortSignal) => {
    if (!today) return [];
    const res = await apiFetch<GrowthAnalytics>(
      `/v1/guardian/students/${studentId}/growth/analytics?month=${encodeURIComponent(calendarMonth)}`,
      { signal }
    );
    return (res?.monthly_calendar?.days || [])
      .filter((d) => (d.homework_total || 0) > 0 || d.has_activity)
      .map((d) => d.date);
  }, [studentId, calendarMonth, today]);
  const monthActiveDates = useGuardianData(loadCalendar).data;
  const activeDateSet = useMemo(() => new Set(monthActiveDates), [monthActiveDates]);

  const calendarCells = useMemo(() => {
    const first = new Date(calMonth.y, calMonth.m, 1);
    const startWeekday = first.getDay();
    const daysInMonth = new Date(calMonth.y, calMonth.m + 1, 0).getDate();
    const cells: Array<{ day: number | null; iso: string }> = [];
    for (let i = 0; i < startWeekday; i++) cells.push({ day: null, iso: "" });
    for (let d = 1; d <= daysInMonth; d++) {
      const iso = `${calMonth.y}-${String(calMonth.m + 1).padStart(2, "0")}-${String(d).padStart(2, "0")}`;
      cells.push({ day: d, iso });
    }
    return cells;
  }, [calMonth]);

  async function toggleAssignment(item: AssignmentItem) {
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/assignments/${item.id}/complete`, {
        method: "PATCH",
        body: JSON.stringify({ completed: !item.completed }),
      });
      onToast(item.completed ? "已恢复为待完成" : `已标记「${item.subject}」完成`);
      await onRefresh();
    } catch (e) {
      onToast(e instanceof Error ? e.message : "操作失败", "err");
    }
  }

  async function confirmAssignment(item: AssignmentItem, action: "confirm-unclear" | "confirm-submission",
                                   details?: Record<string, string | undefined>) {
    setSaving(true);
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/assignments/${item.id}/${action}`, {
        method: "POST",
        body: details && JSON.stringify(details),
      });
      setClarifying(null);
      onToast(action === "confirm-submission" ? "已确认提交" : "已核对");
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "保存失败", "err");
    } finally {
      setSaving(false);
    }
  }

  function handleClarification(event: React.FormEvent<HTMLFormElement>) {
    event.preventDefault();
    if (!clarifying) return;
    const form = new FormData(event.currentTarget);
    void confirmAssignment(clarifying, "confirm-unclear", {
      page_ref: String(form.get("page_ref") || "").trim() || undefined,
      item_range: String(form.get("item_range") || "").trim() || undefined,
      due_at: String(form.get("due_at") || "") || undefined,
    });
  }

  async function deleteAssignment(item: AssignmentItem) {
    if (!window.confirm(`确定删除「${item.subject} · ${item.content.slice(0, 24)}」？`)) return;
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/assignments/${item.id}`, {
        method: "DELETE",
      });
      onToast("已删除该作业");
      await onRefresh();
    } catch (e) {
      onToast(e instanceof Error ? e.message : "删除失败", "err");
    }
  }

  async function handleAddAssignment(e: React.FormEvent) {
    e.preventDefault();
    if (!newContent.trim()) return;
    setSaving(true);
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/assignments`, {
        method: "POST",
        body: JSON.stringify({
          subject: newSubject,
          content: newContent.trim(),
          page_ref: newPageRef.trim() || null,
          submission_mode: "none",
        }),
      });
      setNewContent("");
      setNewPageRef("");
      setAddOpen(false);
      onToast("已添加今日作业");
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "添加失败", "err");
    } finally {
      setSaving(false);
    }
  }

  async function handleAddCustomTask(e: React.FormEvent) {
    e.preventDefault();
    if (!customTitle.trim()) return;
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/custom-tasks`, {
        method: "POST",
        body: JSON.stringify({
          title: customTitle.trim(),
          cadence: customCadence,
        }),
      });
      setCustomTitle("");
      onToast(
        customCadence === "once"
          ? "已添加单次自主任务"
          : customCadence === "daily"
          ? "已添加每日周期任务"
          : "已添加工作日周期任务"
      );
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "添加失败", "err");
    }
  }

  async function toggleCustomTask(id: string, doneToday: boolean) {
    try {
      const res = await apiFetch<{ pet_coins_gained?: number }>(
        `/v1/guardian/students/${studentId}/custom-tasks/${id}`,
        {
          method: "PATCH",
          body: JSON.stringify({ done_today: !doneToday }),
        }
      );
      if (!doneToday && res?.pet_coins_gained) {
        onToast(`打卡完成，宠粮币 +${res.pet_coins_gained}！`);
      } else if (doneToday) {
        onToast("已取消今日打卡");
      }
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "更新失败", "err");
    }
  }

  async function deleteCustomTask(id: string) {
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/custom-tasks/${id}`, {
        method: "DELETE",
      });
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "删除失败", "err");
    }
  }

  const assignments = today?.stages?.homework ?? today?.assignments ?? [];
  const pendingDictation = today?.pending_dictation ?? null;
  const completedCount = assignments.filter((a) => a.completed).length;
  const totalTaskCount = assignments.length + (pendingDictation ? 1 : 0);
  const todos = today?.needs_action || [];
  const reviews = today?.stages?.review || [];
  const previews = today?.stages?.preview || [];
  const classPerformances = today?.class_performances || [];
  const todayClasses = today?.timetable?.today_classes || [];
  const nextClasses = today?.timetable?.next_school_day_classes || [];
  const nextDayLabel = today?.timetable?.next_school_day_label || "下一上学日";
  const prepHints = today?.timetable?.prep_hints || [];

  async function cancelDictation(sessionId: string, title: string) {
    if (!window.confirm(`确定取消听写「${title}」？取消后桌宠将不再把它计入今日待办。`)) return;
    try {
      await apiFetch(`/v1/guardian/dictation/${encodeURIComponent(sessionId)}`, {
        method: "DELETE",
      });
      onToast("已取消该听写任务");
      await onRefresh();
    } catch (e) {
      onToast(e instanceof Error ? e.message : "取消听写失败", "err");
    }
  }

  async function verifyClassPerformance(gid: string, isPraise: boolean) {
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/growth/${gid}/verify`, {
        method: "POST",
      });
      onToast(isPraise ? "已确认教师表扬" : "已确认教师反馈");
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "操作失败", "err");
    }
  }

  return (
    <div className="flex flex-col lg:flex-row gap-6 items-start">
      {/* Main Column */}
      <div className="flex-1 min-w-0 w-full flex flex-col gap-5">
        {/* Header Bar */}
        <div className="flex flex-wrap items-center justify-between gap-3">
          <div className="flex flex-col gap-1">
            <div className="flex items-center gap-2">
              <h1 className="text-xl font-semibold tracking-tight">
                {activeDate === todayStr ? "今日学习" : `历史记录 · ${activeDate}`}
              </h1>
              <Badge variant={completedCount === totalTaskCount && totalTaskCount > 0 ? "success" : "accent"}>
                已完成 {completedCount}/{totalTaskCount}
              </Badge>
            </div>
            <p className="text-xs text-muted-foreground">
              信任孩子，任务完成无需拍照留证；孩子可在 Mosaico 选作业并设定番茄钟专注完成。
            </p>
          </div>
          <div className="flex items-center gap-2">
            <Button variant="outline" size="sm" onClick={onRefresh} disabled={loading}>
              <RefreshCw className={cn("size-3.5", loading && "animate-spin")} />
              刷新
            </Button>
            <Button size="sm" onClick={() => setAddOpen(true)}>
              <Plus className="size-3.5" />
              补录作业
            </Button>
          </div>
        </div>

        {/* Timetable Today Strip */}
        {(todayClasses.length > 0 || nextClasses.length > 0) && (
          <Card>
            <CardContent className="p-4 flex flex-col gap-2">
              {todayClasses.length > 0 && (
                <div className="flex flex-wrap items-center gap-2">
                  <span className="inline-flex items-center gap-1.5 text-xs font-medium text-muted-foreground mr-1">
                    <BookOpen className="size-3.5 text-primary" />
                    今日课表
                  </span>
                  {todayClasses.map((sub, i) => (
                    <Badge key={`tc-${sub}-${i}`} variant="secondary">
                      {sub}
                    </Badge>
                  ))}
                </div>
              )}
              {nextClasses.length > 0 && (
                <div className="flex flex-wrap items-center gap-2 text-xs text-muted-foreground">
                  <span>{nextDayLabel}课程：</span>
                  {nextClasses.map((sub, i) => (
                    <Badge key={`nc-${sub}-${i}`} variant="outline">
                      {sub}
                    </Badge>
                  ))}
                </div>
              )}
              {prepHints.length > 0 && (
                <p className="text-xs text-primary">{prepHints.join(" · ")}</p>
              )}
            </CardContent>
          </Card>
        )}

        {/* Assignments Card */}
        <Card>
          <CardHeader className="flex-row items-center justify-between space-y-0">
            <div className="flex flex-col gap-1">
              <CardTitle>学科作业</CardTitle>
              <CardDescription>来自钉钉班级群自动同步或家长补录，按教材单元自动关联</CardDescription>
            </div>
            {activeDate !== todayStr && (
              <Button variant="ghost" size="sm" onClick={() => onSelectDate("")}>
                回到今日
              </Button>
            )}
          </CardHeader>
          <CardContent className="flex flex-col gap-3">
            {assignments.length === 0 && !pendingDictation ? (
              <div className="rounded-lg border border-dashed border-border py-10 text-center text-sm text-muted-foreground">
                暂无作业记录，可在钉钉转发班级群作业或点击右上角「补录作业」
              </div>
            ) : (
              <>
                {pendingDictation && (
                  <div className="flex flex-col sm:flex-row sm:items-center justify-between gap-3 rounded-lg border border-border bg-card p-3.5 transition-colors hover:border-border/90">
                    <div className="flex flex-col gap-1.5 min-w-0">
                      <div className="flex flex-wrap items-center gap-1.5">
                        <Badge variant="accent">{pendingDictation.subject}</Badge>
                        <Badge variant="outline">语音听写</Badge>
                        <Badge variant="warning">
                          <Clock className="size-3" />
                          {pendingDictation.received_at
                            ? "听写进行中"
                            : pendingDictation.delivered_at
                            ? "桌宠已接收"
                            : "待完成"}
                        </Badge>
                      </div>
                      <p className="text-sm leading-relaxed break-words">
                        {pendingDictation.title}（共 {pendingDictation.word_count} 词）
                      </p>
                    </div>
                    <div className="flex flex-wrap items-center gap-1.5">
                      <Button
                        variant="outline"
                        size="sm"
                        onClick={() => {
                          window.location.hash = "#/skills";
                        }}
                      >
                        查看听写
                      </Button>
                      <Button
                        variant="ghost"
                        size="icon"
                        className="text-muted-foreground hover:text-destructive size-8"
                        onClick={() => cancelDictation(pendingDictation.session_id, pendingDictation.title)}
                        title="取消听写"
                      >
                        <Trash2 className="size-4" />
                      </Button>
                    </div>
                  </div>
                )}
                {assignments.map((item) => (
                <div
                  key={item.id}
                  className={cn(
                    "flex flex-col sm:flex-row sm:items-center justify-between gap-3 rounded-lg border p-3.5 transition-colors",
                    item.completed
                      ? "bg-muted/40 border-border/70"
                      : "bg-card border-border hover:border-border/90"
                  )}
                >
                  <div className="flex flex-col gap-1.5 min-w-0">
                    <div className="flex flex-wrap items-center gap-1.5">
                      <Badge variant={item.completed ? "secondary" : "accent"}>
                        {item.subject}
                      </Badge>
                      {(item.unit_label || item.unit_title) && (
                        <Badge variant="outline" className="text-muted-foreground">
                          {item.unit_label || item.unit_title}
                        </Badge>
                      )}
                      {item.page_ref && (
                        <Badge variant="outline">{item.page_ref}</Badge>
                      )}
                      {item.completed ? (
                        <Badge variant="success">
                          <CheckCircle2 className="size-3" />
                          已完成
                        </Badge>
                      ) : (
                        <Badge variant="warning">
                          <Clock className="size-3" />
                          待完成
                        </Badge>
                      )}
                      {item.submission_status && SUBMISSION_LABELS[item.submission_status] && (
                        <Badge variant="outline">{SUBMISSION_LABELS[item.submission_status]}</Badge>
                      )}
                    </div>
                    <p
                      className={cn(
                        "text-sm leading-relaxed break-words",
                        item.completed && "line-through text-muted-foreground"
                      )}
                    >
                      {item.content}
                    </p>
                  </div>
                  <div className="flex flex-wrap items-center gap-1.5">
                    <Button
                      variant={item.completed ? "outline" : "default"}
                      size="sm"
                      onClick={() => toggleAssignment(item)}
                    >
                      {item.completed ? (
                        <>
                          <RotateCcw className="size-3.5" />
                          恢复待办
                        </>
                      ) : (
                        <>
                          <Check className="size-3.5" />
                          标记完成
                        </>
                      )}
                    </Button>
                    {item.completed && item.submission_status &&
                     !["none", "parent_confirmed", "needs_parent"].includes(item.submission_status) && (
                      <Button variant="outline" size="sm" disabled={saving}
                              onClick={() => confirmAssignment(item, "confirm-submission")}>确认已交</Button>
                    )}
                    <Button
                      variant="ghost"
                      size="icon"
                      className="text-muted-foreground hover:text-destructive size-8"
                      onClick={() => deleteAssignment(item)}
                      title="删除作业"
                    >
                      <Trash2 className="size-4" />
                    </Button>
                  </div>
                </div>
                ))}
              </>
            )}
          </CardContent>
        </Card>

        {/* School Notices / Todos */}
        {todos.length > 0 && (
          <Card>
            <CardHeader>
              <CardTitle>家校通知与家长待办</CardTitle>
              <CardDescription>需家长签字、带物品或确认的事项</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-2.5">
              {todos.map((t) => (
                <div
                  key={t.id}
                  className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-border p-3"
                >
                  <p className={cn("text-sm", t.completed && "line-through text-muted-foreground")}>
                    {t.content}
                  </p>
                  <div className="flex flex-wrap items-center gap-2">
                    {t.subject === "家校通知" ? (
                      <Button variant="outline" size="sm" disabled={saving || t.completed}
                              onClick={() => confirmAssignment(t, "confirm-unclear")}>
                        {t.completed ? "已处理" : "标记已办"}
                      </Button>
                    ) : (
                      <>
                        {t.needs_parent_confirm && (
                          <Button variant="outline" size="sm" disabled={saving} onClick={() => setClarifying(t)}>
                            核对作业
                          </Button>
                        )}
                        {t.submission_status === "needs_parent" && (
                          <Button variant="outline" size="sm" disabled={saving}
                                  onClick={() => confirmAssignment(t, "confirm-submission")}>
                            确认已交
                          </Button>
                        )}
                      </>
                    )}
                  </div>
                </div>
              ))}
            </CardContent>
          </Card>
        )}

        {/* Teacher Feedback / Class Performances */}
        {classPerformances.length > 0 && (
          <Card>
            <CardHeader>
              <CardTitle>今日教师反馈</CardTitle>
            <CardDescription>课堂表扬与学习反馈</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-2.5">
              {classPerformances.map((cp) => (
                <div
                  key={cp.id}
                  className="flex items-center justify-between gap-3 rounded-lg border border-border p-3"
                >
                  <div className="flex flex-col gap-0.5 min-w-0">
                    <span className="text-sm font-medium">{cp.title || "课堂反馈"}</span>
                    <p className="text-xs text-muted-foreground">{cp.content}</p>
                  </div>
                  {cp.verified ? (
                    <Badge variant="success">已确认</Badge>
                  ) : (
                    <Button
                      variant="outline"
                      size="sm"
                      onClick={() => verifyClassPerformance(cp.id, cp.category === "teacher_praise")}
                    >
                      {cp.category === "teacher_praise" ? "确认表扬" : "确认反馈"}
                    </Button>
                  )}
                </div>
              ))}
            </CardContent>
          </Card>
        )}

        {/* Review + Preview Grid */}
        <div className="grid grid-cols-1 md:grid-cols-2 gap-4">
          <Card>
            <CardHeader>
              <CardTitle className="flex items-center gap-1.5">
                <Sparkles className="size-4 text-primary" />
                今日巩固队列
              </CardTitle>
              <CardDescription>来自错词本、单元卷薄弱点与隔日复练</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-2">
              {reviews.length === 0 ? (
                <p className="text-xs text-muted-foreground py-3">今日暂无待巩固项</p>
              ) : (
                reviews.map((r) => (
                  <div
                    key={r.id}
                    className="rounded-lg border border-border bg-muted/30 p-3 flex flex-col gap-1"
                  >
                    <div className="flex items-center justify-between">
                      <Badge variant="outline">{r.topic_id || "知识点巩固"}</Badge>
                      <span className="text-[11px] text-muted-foreground">{r.status}</span>
                    </div>
                    <p className="text-xs leading-relaxed">
                      {r.method_note || r.problem_id || "待复练"}
                    </p>
                  </div>
                ))
              )}
            </CardContent>
          </Card>

          <Card>
            <CardHeader className="flex-row items-center justify-between gap-2 space-y-0">
              <div className="flex flex-col gap-1">
                <CardTitle>今日自主任务 / 预习</CardTitle>
                <CardDescription>今日待打卡的自定义任务与预习安排</CardDescription>
              </div>
              <Button
                variant="ghost"
                size="sm"
                onClick={() => {
                  window.location.hash = "#/settings/schedule";
                }}
              >
                去设置管理
              </Button>
            </CardHeader>
            <CardContent className="flex flex-col gap-2">
              {customTasks.filter((ct) => ct.status === "active" && ct.scheduled_today).length ===
                0 && previews.length === 0 ? (
                <p className="text-xs text-muted-foreground py-3">
                  今日暂无自定义任务，可在「设置 → 课表与定时提醒」添加单次或周期任务
                </p>
              ) : (
                <>
                  {customTasks
                    .filter((ct) => ct.status === "active" && ct.scheduled_today)
                    .map((ct) => {
                      const cadenceLabel =
                        ct.cadence === "once"
                          ? "单次"
                          : ct.cadence === "weekdays"
                          ? "工作日"
                          : "每天";
                      return (
                        <div
                          key={ct.id}
                          className="flex items-center justify-between gap-2 rounded-lg border border-border px-3 py-2.5"
                        >
                          <button
                            type="button"
                            onClick={() => toggleCustomTask(ct.id, ct.done_today)}
                            className="flex items-center gap-2 text-left text-xs flex-1 min-w-0 cursor-pointer"
                          >
                            <span
                              className={cn(
                                "size-4 rounded border flex items-center justify-center shrink-0",
                                ct.done_today
                                  ? "bg-primary border-primary text-primary-foreground"
                                  : "border-input"
                              )}
                            >
                              {ct.done_today && <Check className="size-3" />}
                            </span>
                            <span
                              className={cn(
                                "truncate text-sm",
                                ct.done_today && "line-through text-muted-foreground"
                              )}
                            >
                              {ct.title}
                            </span>
                            <Badge
                              variant={ct.cadence === "once" ? "outline" : "accent"}
                              className="shrink-0 text-[10px] px-1.5 py-0"
                            >
                              {cadenceLabel}
                            </Badge>
                            {ct.cadence !== "once" && ct.streak_days > 0 && (
                              <span className="text-[11px] text-muted-foreground shrink-0">
                                连{ct.streak_days}天
                              </span>
                            )}
                          </button>
                          <Badge variant={ct.done_today ? "success" : "secondary"} className="shrink-0">
                            {ct.done_today ? "已完成" : "待打卡"}
                          </Badge>
                        </div>
                      );
                    })}
                  {previews.map((p, idx) => (
                    <div
                      key={p.id || idx}
                      className="rounded-lg border border-border bg-accent/40 p-2.5"
                    >
                      <span className="text-xs font-medium text-accent-foreground">
                        预习 · {p.subject}
                      </span>
                      <p className="text-xs text-muted-foreground mt-0.5">{p.content}</p>
                    </div>
                  ))}
                </>
              )}
            </CardContent>
          </Card>
        </div>
      </div>

      {/* Right Context Rail: ONLY visible on Today tab */}
      <aside className="w-full lg:w-[276px] shrink-0 lg:sticky lg:top-20 flex flex-col gap-4">
        <Card>
          <CardHeader className="pb-2">
            <div className="flex items-center justify-between">
              <CardTitle className="text-sm flex items-center gap-1.5">
                <CalendarIcon className="size-4 text-primary" />
                历史日历
              </CardTitle>
              <div className="flex items-center gap-1">
                <Button
                  variant="ghost"
                  size="icon"
                  className="size-7"
                  onClick={() =>
                    setCalMonth((p) =>
                      p.m === 0 ? { y: p.y - 1, m: 11 } : { y: p.y, m: p.m - 1 }
                    )
                  }
                >
                  <ChevronLeft className="size-4" />
                </Button>
                <span className="text-xs font-medium tabular-nums">
                  {calMonth.y}年{calMonth.m + 1}月
                </span>
                <Button
                  variant="ghost"
                  size="icon"
                  className="size-7"
                  onClick={() =>
                    setCalMonth((p) =>
                      p.m === 11 ? { y: p.y + 1, m: 0 } : { y: p.y, m: p.m + 1 }
                    )
                  }
                >
                  <ChevronRight className="size-4" />
                </Button>
              </div>
            </div>
          </CardHeader>
          <CardContent className="pt-2">
            <div className="grid grid-cols-7 text-center text-[11px] text-muted-foreground mb-1.5">
              {["日", "一", "二", "三", "四", "五", "六"].map((w) => (
                <span key={w} className="py-1">
                  {w}
                </span>
              ))}
            </div>
            <div className="grid grid-cols-7 gap-1">
              {calendarCells.map((cell, idx) => {
                if (!cell.day) return <span key={idx} />;
                const isSelected = cell.iso === activeDate;
                const isToday = cell.iso === todayStr;
                const hasData = activeDateSet.has(cell.iso);
                return (
                  <button
                    key={cell.iso}
                    type="button"
                    onClick={() => onSelectDate(cell.iso)}
                    className={cn(
                      "relative h-8 rounded-md text-xs font-medium transition-colors cursor-pointer flex items-center justify-center",
                      isSelected
                        ? "bg-primary text-primary-foreground shadow-xs"
                        : isToday
                        ? "bg-accent text-accent-foreground font-semibold"
                        : "hover:bg-secondary text-foreground"
                    )}
                  >
                    {cell.day}
                    {hasData && !isSelected && (
                      <span className="absolute bottom-1 size-1 rounded-full bg-primary" />
                    )}
                  </button>
                );
              })}
            </div>
            <div className="mt-3 pt-3 border-t border-border flex items-center justify-between text-xs">
              <span className="text-muted-foreground">当前查看：{activeDate}</span>
              {activeDate !== todayStr && (
                <button
                  type="button"
                  className="text-primary font-medium hover:underline cursor-pointer"
                  onClick={() => onSelectDate("")}
                >
                  回今日
                </button>
              )}
            </div>
          </CardContent>
        </Card>

        {pet && (
          <Card
            onClick={() => {
              window.location.hash = "#/settings/pet";
            }}
            className="overflow-hidden cursor-pointer transition-colors hover:border-primary/50"
          >
            <div className="p-4 flex flex-col gap-3.5">
              <div className="flex items-center gap-3">
                <div
                  className="relative size-14 shrink-0 rounded-xl border border-border bg-cover bg-center overflow-hidden"
                  style={{
                    backgroundImage: `url(${
                      pet.is_runaway
                        ? "/guardian/assets/anime/scene_runaway_empty_nest.png"
                        : pet.stage_url || "/guardian/assets/pets/stage_lv1.png"
                    })`,
                  }}
                >
                  {!pet.is_runaway && pet.atlas_url && (
                    <div
                      className="absolute inset-0"
                      style={{
                        backgroundImage: `url(${pet.atlas_url})`,
                        backgroundSize: "400% 400%",
                        backgroundPosition: "0% 0%",
                        imageRendering: "pixelated",
                      }}
                    />
                  )}
                </div>
                <div className="flex flex-col gap-0.5 min-w-0 flex-1">
                  <div className="flex items-center justify-between gap-1.5">
                    <span className="text-sm font-semibold truncate">
                      {pet.pet_name || "暖暖"}
                    </span>
                    <span className="inline-flex items-center gap-1 rounded-full bg-amber-50 border border-amber-200 px-2 py-0.5 text-xs font-semibold text-amber-800 tabular-nums shrink-0">
                      <Coins className="size-3 text-amber-600" />
                      {pet.coins ?? 0}
                    </span>
                  </div>
                  <span className="text-xs text-muted-foreground truncate">
                    {pet.breed_cn || pet.breed_name || "桌宠"} · Lv.{pet.habitat_lv ?? 1}{" "}
                    {pet.habitat_name || "温馨小窝"}
                  </span>
                </div>
              </div>

              <div className="grid grid-cols-2 gap-2.5">
                <div className="flex flex-col gap-1">
                  <div className="flex items-center justify-between text-[11px]">
                    <span className="text-muted-foreground">饱食</span>
                    <span className="font-medium tabular-nums">{pet.hunger ?? 0}%</span>
                  </div>
                  <div className="h-1.5 rounded-full bg-secondary overflow-hidden">
                    <div
                      className="h-full rounded-full bg-emerald-500 transition-all"
                      style={{ width: `${Math.max(0, Math.min(100, pet.hunger ?? 0))}%` }}
                    />
                  </div>
                </div>
                <div className="flex flex-col gap-1">
                  <div className="flex items-center justify-between text-[11px]">
                    <span className="text-muted-foreground">开心</span>
                    <span className="font-medium tabular-nums">{pet.happiness ?? 0}%</span>
                  </div>
                  <div className="h-1.5 rounded-full bg-secondary overflow-hidden">
                    <div
                      className="h-full rounded-full bg-primary transition-all"
                      style={{ width: `${Math.max(0, Math.min(100, pet.happiness ?? 0))}%` }}
                    />
                  </div>
                </div>
              </div>

              <div className="pt-2.5 border-t border-border flex items-center justify-between text-xs font-medium text-primary">
                <span>进入宠物小屋（喂食 / 换宠）</span>
                <ArrowRight className="size-3.5" />
              </div>
            </div>
          </Card>
        )}
      </aside>

      {/* Add Assignment Dialog */}
      <Dialog open={clarifying !== null} onOpenChange={(open) => { if (!open) setClarifying(null); }}>
        {clarifying && (
          <DialogContent>
            <DialogHeader>
              <DialogTitle>核对作业</DialogTitle>
              <DialogDescription>{clarifying.unclear_reason || clarifying.content}</DialogDescription>
            </DialogHeader>
            <form className="flex flex-col gap-3" onSubmit={handleClarification}>
              <Label htmlFor="clarify-page">页码或单元</Label>
              <Input id="clarify-page" name="page_ref" defaultValue={clarifying.page_ref ?? ""} maxLength={64} />
              <Label htmlFor="clarify-range">题目范围</Label>
              <Input id="clarify-range" name="item_range" defaultValue={clarifying.item_range ?? ""} maxLength={128} />
              <Label htmlFor="clarify-due">截止时间（家庭时区）</Label>
              <Input id="clarify-due" name="due_at" type="datetime-local" />
              <Button type="submit" disabled={saving}>保存核对结果</Button>
            </form>
          </DialogContent>
        )}
      </Dialog>

      <Dialog open={addOpen} onOpenChange={setAddOpen}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>补录今日作业</DialogTitle>
            <DialogDescription>
              录入后将自动关联对应教材单元，并同步到 Mosaico 桌宠今日作业列表。
            </DialogDescription>
          </DialogHeader>
          <form onSubmit={handleAddAssignment} className="flex flex-col gap-4">
            <div className="grid grid-cols-2 gap-3">
              <div className="flex flex-col gap-1.5">
                <Label>学科</Label>
                <Select value={newSubject} onValueChange={setNewSubject}>
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectGroup>
                      {SUBJECTS.map((s) => (
                        <SelectItem key={s} value={s}>
                          {s}
                        </SelectItem>
                      ))}
                    </SelectGroup>
                  </SelectContent>
                </Select>
              </div>
              <div className="flex flex-col gap-1.5">
                <Label htmlFor="page-ref">页码/单元（可选）</Label>
                <Input
                  id="page-ref"
                  value={newPageRef}
                  onChange={(e) => setNewPageRef(e.target.value)}
                  placeholder="例如：P42 或 第3单元"
                />
              </div>
            </div>
            <div className="flex flex-col gap-1.5">
              <Label htmlFor="asg-content">作业内容</Label>
              <Textarea
                id="asg-content"
                value={newContent}
                onChange={(e) => setNewContent(e.target.value)}
                placeholder="例如：数学练习册第42页 1-4题"
                required
              />
            </div>
            <div className="flex justify-end gap-2">
              <Button type="button" variant="outline" onClick={() => setAddOpen(false)}>
                取消
              </Button>
              <Button type="submit" disabled={saving}>
                {saving ? "保存中..." : "保存作业"}
              </Button>
            </div>
          </form>
        </DialogContent>
      </Dialog>
    </div>
  );
}
