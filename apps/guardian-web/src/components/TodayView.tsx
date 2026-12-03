import { useEffect, useMemo, useState } from "react";
import {
  BookOpen,
  Calendar as CalendarIcon,
  Check,
  CheckCircle2,
  ChevronLeft,
  ChevronRight,
  Clock,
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
import { cn } from "@/lib/utils";

interface TodayViewProps {
  studentId: string;
  today: TodayResponse | null;
  customTasks: CustomTaskItem[];
  pet: PetSummary | null;
  activeDates: string[];
  selectedDate: string;
  loading: boolean;
  onSelectDate: (date: string) => void;
  onRefresh: () => Promise<void>;
  onToast: (msg: string, tone?: "ok" | "err") => void;
}

const SUBJECTS = ["数学", "语文", "英语", "科学", "其他"];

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
  activeDates,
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

  const [customTitle, setCustomTitle] = useState("");
  const [customCadence, setCustomCadence] = useState<"once" | "daily" | "weekdays">("once");

  const todayStr = todayIsoLocal();
  const activeDate = selectedDate || today?.selected_date || todayStr;
  const [calMonth, setCalMonth] = useState(() => {
    const parts = activeDate.split("-").map(Number);
    return { y: parts[0] || new Date().getFullYear(), m: (parts[1] || 1) - 1 };
  });

  const [monthActiveDates, setMonthActiveDates] = useState<string[]>(activeDates || []);
  useEffect(() => {
    setMonthActiveDates(activeDates || []);
  }, [activeDates]);

  useEffect(() => {
    if (!studentId) return;
    const ym = `${calMonth.y}-${String(calMonth.m + 1).padStart(2, "0")}`;
    apiFetch<GrowthAnalytics>(
      `/v1/guardian/students/${studentId}/growth/analytics?month=${encodeURIComponent(ym)}`
    )
      .then((res) => {
        if (res?.monthly_calendar?.days) {
          setMonthActiveDates(
            res.monthly_calendar.days
              .filter((d) => (d.homework_total || 0) > 0 || d.has_activity)
              .map((d) => d.date)
          );
        }
      })
      .catch(() => {});
  }, [studentId, calMonth.y, calMonth.m]);

  const activeDateSet = useMemo(() => new Set<string>(monthActiveDates), [monthActiveDates]);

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
      await apiFetch(`/v1/guardian/students/${studentId}/custom-tasks/${id}`, {
        method: "PATCH",
        body: JSON.stringify({ done_today: !doneToday }),
      });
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
  const completedCount = assignments.filter((a) => a.completed).length;
  const todos = today?.needs_action || [];
  const reviews = today?.stages?.review || [];
  const previews = today?.stages?.preview || [];
  const classPerformances = today?.class_performances || [];
  const todayClasses = today?.timetable?.today_classes || [];
  const nextClasses = today?.timetable?.next_school_day_classes || [];
  const nextDayLabel = today?.timetable?.next_school_day_label || "下一上学日";
  const prepHints = today?.timetable?.prep_hints || [];

  async function verifyClassPerformance(gid: string) {
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/growth/${gid}/verify`, {
        method: "POST",
      });
      onToast("已确认教师表扬");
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
              <Badge variant={completedCount === assignments.length && assignments.length > 0 ? "success" : "accent"}>
                已完成 {completedCount}/{assignments.length}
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
              <Button variant="ghost" size="sm" onClick={() => onSelectDate(todayStr)}>
                回到今日
              </Button>
            )}
          </CardHeader>
          <CardContent className="flex flex-col gap-3">
            {assignments.length === 0 ? (
              <div className="rounded-lg border border-dashed border-border py-10 text-center text-sm text-muted-foreground">
                暂无作业记录，可在钉钉转发班级群作业或点击右上角「补录作业」
              </div>
            ) : (
              assignments.map((item) => (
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
                  <div className="flex items-center gap-1.5 shrink-0">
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
              ))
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
                  className="flex items-center justify-between gap-3 rounded-lg border border-border p-3"
                >
                  <p className={cn("text-sm", t.completed && "line-through text-muted-foreground")}>
                    {t.content}
                  </p>
                  <Button variant="outline" size="sm" onClick={() => toggleAssignment(t)}>
                    {t.completed ? "已处理" : "标记已办"}
                  </Button>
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
              <CardDescription>来自钉钉班级群的课堂表扬与反馈</CardDescription>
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
                    <Button variant="outline" size="sm" onClick={() => verifyClassPerformance(cp.id)}>
                      确认表扬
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
            <CardHeader>
              <CardTitle>自主加练 / 预习</CardTitle>
              <CardDescription>支持添加单次临时任务，或每天/工作日周期任务</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-3">
              <form onSubmit={handleAddCustomTask} className="flex flex-wrap gap-2">
                <Input
                  value={customTitle}
                  onChange={(e) => setCustomTitle(e.target.value)}
                  placeholder="例如：课外阅读 20 分钟"
                  className="flex-1 min-w-[150px]"
                />
                <Select
                  value={customCadence}
                  onValueChange={(v) => setCustomCadence(v as "once" | "daily" | "weekdays")}
                >
                  <SelectTrigger className="w-[116px] text-xs">
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectGroup>
                      <SelectItem value="once">仅今天(单次)</SelectItem>
                      <SelectItem value="daily">每天(周期)</SelectItem>
                      <SelectItem value="weekdays">工作日(周期)</SelectItem>
                    </SelectGroup>
                  </SelectContent>
                </Select>
                <Button type="submit" size="sm" variant="secondary">
                  添加
                </Button>
              </form>
              <div className="flex flex-col gap-2">
                {customTasks.map((ct) => {
                  const cadenceLabel =
                    ct.cadence === "once"
                      ? "单次"
                      : ct.cadence === "weekdays"
                      ? "工作日"
                      : "每天";
                  return (
                    <div
                      key={ct.id}
                      className="flex items-center justify-between gap-2 rounded-lg border border-border px-3 py-2"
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
                            "truncate",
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
                      <Button
                        variant="ghost"
                        size="icon"
                        className="size-7 text-muted-foreground hover:text-destructive shrink-0"
                        onClick={() => deleteCustomTask(ct.id)}
                      >
                        <Trash2 className="size-3.5" />
                      </Button>
                    </div>
                  );
                })}
                {previews.map((p, idx) => (
                  <div key={p.id || idx} className="rounded-lg border border-border bg-accent/40 p-2.5">
                    <span className="text-xs font-medium text-accent-foreground">
                      预习 · {p.subject}
                    </span>
                    <p className="text-xs text-muted-foreground mt-0.5">{p.content}</p>
                  </div>
                ))}
              </div>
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
                  onClick={() => onSelectDate(todayStr)}
                >
                  回今日
                </button>
              )}
            </div>
          </CardContent>
        </Card>

        {pet && (
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">Mosaico 桌宠状态</CardTitle>
              <CardDescription>{pet.habitat_name || "温暖小窝"}</CardDescription>
            </CardHeader>
            <CardContent className="flex flex-col gap-2 text-xs">
              <div className="flex items-center justify-between">
                <span className="text-muted-foreground">当前宠物</span>
                <span className="font-medium">
                  {pet.pet_name || "暖暖"} ({pet.breed_cn || pet.breed_name || "桌宠"})
                </span>
              </div>
              <div className="flex items-center justify-between">
                <span className="text-muted-foreground">宠粮币</span>
                <Badge variant="accent">{pet.coins ?? 0} 枚</Badge>
              </div>
              <div className="flex items-center justify-between">
                <span className="text-muted-foreground">饱食 / 开心</span>
                <span className="tabular-nums font-medium">
                  {pet.hunger ?? 0}% / {pet.happiness ?? 0}%
                </span>
              </div>
            </CardContent>
          </Card>
        )}
      </aside>

      {/* Add Assignment Dialog */}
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
