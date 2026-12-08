import { useCallback, useMemo, useState } from "react";
import {
  Award,
  BookMarked,
  Brain,
  FileCheck2,
  Heart,
  MessageSquare,
  Plus,
  RefreshCw,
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
import { Tabs, TabsContent, TabsList, TabsTrigger } from "@/components/ui/tabs";
import { Textarea } from "@/components/ui/textarea";
import { apiFetch, type GrowthAnalytics } from "@/lib/api";
import { useGuardianData } from "@/lib/useGuardianData";
import { cn } from "@/lib/utils";

interface GrowthViewProps {
  studentId: string;
  studentName: string;
  analytics: GrowthAnalytics | null;
  loading: boolean;
  onRefresh: () => Promise<void>;
  onToast: (msg: string, tone?: "ok" | "err") => void;
}

const SUBJECT_NAMES = ["语文", "数学", "英语", "科学"];

interface LearningMemory {
  id: string;
  summary?: string;
  content?: string;
  category?: string;
  created_at?: string;
}

interface Conversation {
  id: string;
  user_text?: string;
  assistant_text?: string;
  skill_name?: string;
  created_at?: string;
}

function statusBadgeVariant(status: string): "success" | "accent" | "warning" | "secondary" {
  if (status === "mastered") return "success";
  if (status === "in_progress" || status === "practiced") return "accent";
  if (status === "needs_review" || status === "weak") return "warning";
  return "secondary";
}

export function GrowthView({
  studentId,
  studentName,
  analytics,
  loading,
  onRefresh,
  onToast,
}: GrowthViewProps) {
  const curriculumList = useMemo(() => analytics?.curriculum_progress || [], [analytics]);
  const [activeSubjectKey, setActiveSubjectKey] = useState<string>("chinese");
  const effectiveKey = curriculumList.some((c) => c.subject_key === activeSubjectKey)
    ? activeSubjectKey
    : curriculumList[0]?.subject_key || "chinese";

  const [examOpen, setExamOpen] = useState(false);
  const [examSubject, setExamSubject] = useState("数学");
  const [examUnit, setExamUnit] = useState("1");
  const [examScore, setExamScore] = useState("");
  const [examWeakPoints, setExamWeakPoints] = useState("");
  const [examSummary, setExamSummary] = useState("");
  const [examSaving, setExamSaving] = useState(false);

  const [praiseOpen, setPraiseOpen] = useState(false);
  const [praiseSubject, setPraiseSubject] = useState("综合");
  const [praiseTeacher, setPraiseTeacher] = useState("");
  const [praiseTitle, setPraiseTitle] = useState("");
  const [praiseContent, setPraiseContent] = useState("");
  const [praiseSaving, setPraiseSaving] = useState(false);

  // Memories & Conversations
  const [convDay, setConvDay] = useState("");
  const [conversationRevision, setConversationRevision] = useState(0);
  const loadMemories = useCallback((signal: AbortSignal) => (
    apiFetch<LearningMemory[]>(`/v1/guardian/students/${studentId}/memories`, { signal })
  ), [studentId]);
  const loadConversations = useCallback((signal: AbortSignal) => {
    const qs = convDay ? `?day=${encodeURIComponent(convDay)}` : "";
    return apiFetch<Conversation[]>(`/v1/guardian/students/${studentId}/conversations${qs}`, { signal });
  }, [studentId, convDay, conversationRevision]);
  const memoryData = useGuardianData(loadMemories);
  const conversationData = useGuardianData(loadConversations);
  const memories = Array.isArray(memoryData.data) ? memoryData.data : [];
  const conversations = Array.isArray(conversationData.data) ? conversationData.data : [];

  async function deleteMemory(memId: string) {
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/memories/${memId}`, { method: "DELETE" });
      await memoryData.refresh();
      onToast("已删除该条学习记忆");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "删除失败", "err");
    }
  }

  async function clearConversations() {
    if (!window.confirm("确定清空该孩子的历史语音对话记录？")) return;
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/conversations`, { method: "DELETE" });
      setConversationRevision((revision) => revision + 1);
      onToast("已清空语音对话记录");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "清空失败", "err");
    }
  }

  async function handleAddExam(e: React.FormEvent) {
    e.preventDefault();
    setExamSaving(true);
    try {
      const weak = examWeakPoints
        .split(/[,，;\n]/)
        .map((s) => s.trim())
        .filter(Boolean);
      await apiFetch(`/v1/guardian/students/${studentId}/unit-exams`, {
        method: "POST",
        body: JSON.stringify({
          subject: examSubject,
          unit_index: Number(examUnit) || 1,
          score: examScore ? Number(examScore) : null,
          max_score: 100,
          weak_points: weak,
          summary: examSummary.trim(),
        }),
      });
      setExamOpen(false);
      setExamScore("");
      setExamWeakPoints("");
      setExamSummary("");
      onToast("已记录单元测验并更新掌握度");
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "录入失败", "err");
    } finally {
      setExamSaving(false);
    }
  }

  async function handleAddPraise(e: React.FormEvent) {
    e.preventDefault();
    if (!praiseTitle.trim()) return;
    setPraiseSaving(true);
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/praise`, {
        method: "POST",
        body: JSON.stringify({
          subject: praiseSubject,
          teacher_name: praiseTeacher.trim() || "老师",
          title: praiseTitle.trim(),
          content: praiseContent.trim() || praiseTitle.trim(),
        }),
      });
      setPraiseOpen(false);
      setPraiseTitle("");
      setPraiseContent("");
      onToast("已记录教师表扬");
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "补录失败", "err");
    } finally {
      setPraiseSaving(false);
    }
  }

  const masteredUnits = curriculumList.reduce((acc, c) => acc + (c.mastered_units || 0), 0);
  const totalUnits = curriculumList.reduce((acc, c) => acc + (c.total_units || 0), 0);
  const praises = analytics?.teacher_praise_board?.items || [];
  const emotions = analytics?.emotion_barometer?.recent_signals || [];
  const methodCards = analytics?.method_cards || [];

  return (
    <div className="flex flex-col gap-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-col gap-1">
          <h1 className="text-xl font-semibold tracking-tight">成长与学情</h1>
          <p className="text-xs text-muted-foreground">
            {studentName} 的教材单元掌握度、关联作业练习统计、教师表扬与伴学洞察
          </p>
        </div>
        <div className="flex items-center gap-2">
          <Button variant="outline" size="sm" onClick={onRefresh} disabled={loading}>
            <RefreshCw className={cn("size-3.5", loading && "animate-spin")} />
            刷新
          </Button>
          <Button size="sm" onClick={() => setExamOpen(true)}>
            <FileCheck2 className="size-3.5" />
            录入单元卷
          </Button>
        </div>
      </div>

      {/* KPI Cards */}
      <div className="grid grid-cols-2 lg:grid-cols-4 gap-3">
        <Card>
          <CardContent className="p-4 flex flex-col gap-1">
            <span className="text-xs text-muted-foreground">近7天作业完成率</span>
            <span className="text-2xl font-semibold tabular-nums">
              {analytics?.habit_summary?.avg_homework_pct_7d ?? 0}%
            </span>
          </CardContent>
        </Card>
        <Card>
          <CardContent className="p-4 flex flex-col gap-1">
            <span className="text-xs text-muted-foreground">教材掌握单元</span>
            <span className="text-2xl font-semibold tabular-nums">
              {masteredUnits}
              <span className="text-xs font-normal text-muted-foreground ml-1">
                / {totalUnits}
              </span>
            </span>
          </CardContent>
        </Card>
        <Card>
          <CardContent className="p-4 flex flex-col gap-1">
            <span className="text-xs text-muted-foreground">最长连续打卡</span>
            <span className="text-2xl font-semibold tabular-nums">
              {analytics?.habit_summary?.max_streak_days ?? 0}
              <span className="text-xs font-normal text-muted-foreground ml-1">天</span>
            </span>
          </CardContent>
        </Card>
        <Card>
          <CardContent className="p-4 flex flex-col gap-1">
            <span className="text-xs text-muted-foreground">收获教师表扬</span>
            <span className="text-2xl font-semibold tabular-nums">
              {analytics?.teacher_praise_board?.total_count ?? praises.length}
              <span className="text-xs font-normal text-muted-foreground ml-1">次</span>
            </span>
          </CardContent>
        </Card>
      </div>

      {/* Curriculum Unit Mastery */}
      <Card>
        <CardHeader>
          <CardTitle className="flex items-center gap-1.5">
            <BookMarked className="size-4 text-primary" />
            教材学情与单元进度
          </CardTitle>
          <CardDescription>
            自动关联每日作业练习与单元卷成绩，薄弱点自动进入次日巩固队列
          </CardDescription>
        </CardHeader>
        <CardContent>
          {curriculumList.length === 0 ? (
            <div className="rounded-lg border border-dashed border-border py-8 text-center text-xs text-muted-foreground">
              暂无教材单元目录，请先在「设置 → 孩子档案」确认教材版本
            </div>
          ) : (
            <Tabs value={effectiveKey} onValueChange={setActiveSubjectKey}>
              <TabsList className="flex-wrap h-auto">
                {curriculumList.map((c) => (
                  <TabsTrigger key={c.subject_key} value={c.subject_key}>
                    {c.subject_cn} · {c.progress_pct}%
                  </TabsTrigger>
                ))}
              </TabsList>
              {curriculumList.map((c) => (
                <TabsContent key={c.subject_key} value={c.subject_key} className="flex flex-col gap-3">
                  <div className="flex flex-wrap items-center justify-between gap-2 text-xs text-muted-foreground">
                    <span>
                      {c.book_title || `${c.subject_cn}教材`}
                      {c.series ? `（${c.series} · 共 ${c.total_units} 个单元）` : ""}
                    </span>
                    <Badge variant="accent">
                      已掌握 {c.mastered_units}/{c.total_units} 单元
                    </Badge>
                  </div>
                  <div className="grid grid-cols-1 md:grid-cols-2 gap-3">
                    {c.units.map((u) => (
                      <div
                        key={u.unit_index}
                        className="rounded-lg border border-border bg-card p-3.5 flex flex-col gap-2"
                      >
                        <div className="flex items-start justify-between gap-2">
                          <span className="text-sm font-medium leading-snug">
                            第 {u.unit_index} 单元 · {u.title}
                          </span>
                          <Badge variant={statusBadgeVariant(u.status)} className="shrink-0">
                            {u.status_cn || "暂无记录"}
                          </Badge>
                        </div>
                        <div className="flex flex-wrap items-center gap-2 text-xs text-muted-foreground">
                          <span>
                            关联练习 {u.practice_done ?? 0}/{u.practice_total ?? 0} 项
                          </span>
                          {u.score != null && <Badge variant="outline">单元卷 {u.score} 分</Badge>}
                        </div>
                        {u.weak_points && u.weak_points.length > 0 && (
                          <p className="text-xs text-amber-700 bg-amber-50 rounded-md px-2.5 py-1.5">
                            薄弱点：{u.weak_points.join("、")}
                          </p>
                        )}
                      </div>
                    ))}
                  </div>
                </TabsContent>
              ))}
            </Tabs>
          )}
        </CardContent>
      </Card>

      {/* Bottom 2-column grid */}
      <div className="grid grid-cols-1 lg:grid-cols-2 gap-4">
        <Card>
          <CardHeader className="flex-row items-center justify-between space-y-0">
            <div className="flex flex-col gap-1">
              <CardTitle className="flex items-center gap-1.5">
                <Award className="size-4 text-primary" />
                教师表扬看板
              </CardTitle>
              <CardDescription>来自钉钉班级群自动抓取或家长手动补录</CardDescription>
            </div>
            <Button variant="outline" size="sm" onClick={() => setPraiseOpen(true)}>
              <Plus className="size-3.5" />
              补录表扬
            </Button>
          </CardHeader>
          <CardContent className="flex flex-col gap-2.5">
            {praises.length === 0 ? (
              <p className="text-xs text-muted-foreground py-4">暂无教师表扬记录</p>
            ) : (
              praises.map((p) => (
                <div key={p.id} className="rounded-lg border border-border p-3 flex flex-col gap-1">
                  <div className="flex items-center justify-between gap-2">
                    <span className="text-sm font-medium">{p.title}</span>
                    <Badge variant="secondary">{p.teacher_name || p.subject || "老师"}</Badge>
                  </div>
                  <p className="text-xs text-muted-foreground leading-relaxed">{p.content}</p>
                  {(p.date || p.source) && (
                    <p className="text-xs text-muted-foreground">{[p.date, p.source].filter(Boolean).join(" · ")}</p>
                  )}
                </div>
              ))
            )}
          </CardContent>
        </Card>

        <Card>
          <CardHeader>
            <CardTitle className="flex items-center gap-1.5">
              <Heart className="size-4 text-primary" />
              情绪关怀与方法卡
            </CardTitle>
            <CardDescription>隔天独立复练通过后自动解锁学习方法卡</CardDescription>
          </CardHeader>
          <CardContent className="flex flex-col gap-2.5">
            {analytics?.emotion_barometer?.latest_parent_tip && (
              <div className="rounded-lg border border-blue-200 bg-accent/50 p-3 text-xs text-accent-foreground">
                <span className="font-medium">伴学建议：</span>
                {analytics.emotion_barometer.latest_parent_tip}
              </div>
            )}
            {(analytics?.habit_summary?.tasks || []).length > 0 && (
              <div className="flex flex-wrap gap-1.5">
                {(analytics?.habit_summary?.tasks || []).map((t) => (
                  <Badge key={t.id} variant={t.done_today ? "success" : "secondary"}>
                    {t.title} · 连续 {t.streak_days} 天
                  </Badge>
                ))}
              </div>
            )}
            {methodCards.map((m) => (
              <div
                key={m.id}
                className="rounded-lg border border-border bg-accent/30 p-3 flex flex-col gap-1"
              >
                <div className="flex items-center gap-1.5 text-sm font-medium">
                  <Sparkles className="size-3.5 text-primary" />
                  {m.title}
                </div>
                <p className="text-xs text-muted-foreground">{m.summary || m.method_note}</p>
              </div>
            ))}
            {emotions.map((em, i) => (
              <div key={em.id || i} className="rounded-lg border border-border p-3 text-xs">
                <span className="font-medium">{em.label || "情绪提示"}：</span>
                <span className="text-muted-foreground">{em.summary}</span>
              </div>
            ))}
            {methodCards.length === 0 && emotions.length === 0 && (
              <p className="text-xs text-muted-foreground py-4">
                学习状态平稳，隔天复练通过后将在此沉淀方法卡
              </p>
            )}
          </CardContent>
        </Card>
      </div>

      {/* Learning Memories & Voice Conversations */}
      <div className="grid grid-cols-1 lg:grid-cols-2 gap-4">
        <Card>
          <CardHeader>
            <CardTitle className="flex items-center gap-1.5">
              <Brain className="size-4 text-primary" />
              学习记忆
            </CardTitle>
            <CardDescription>芽米记住的孩子学习偏好与有效方法，可随时删除</CardDescription>
          </CardHeader>
          <CardContent className="flex flex-col gap-2">
            {memories.length === 0 ? (
              <p className="text-xs text-muted-foreground py-4">暂无学习记忆</p>
            ) : (
              memories.map((m) => (
                <div
                  key={m.id}
                  className="flex items-start justify-between gap-2 rounded-lg border border-border p-3 text-xs"
                >
                  <p className="leading-relaxed">{m.summary || m.content}</p>
                  <Button
                    variant="ghost"
                    size="icon"
                    className="size-7 shrink-0 text-muted-foreground hover:text-destructive"
                    onClick={() => deleteMemory(m.id)}
                  >
                    <Trash2 className="size-3.5" />
                  </Button>
                </div>
              ))
            )}
          </CardContent>
        </Card>

        <Card>
          <CardHeader className="flex-row items-center justify-between gap-2 space-y-0">
            <div className="flex flex-col gap-1">
              <CardTitle className="flex items-center gap-1.5">
                <MessageSquare className="size-4 text-primary" />
                语音对话记录
              </CardTitle>
              <CardDescription>按日期筛选孩子与 Mosaico 的伴学对话</CardDescription>
            </div>
            <div className="flex flex-wrap items-center gap-1.5">
              <Button
                variant="outline"
                size="sm"
                className="h-8 text-xs px-2"
                onClick={() => {
                  const d = new Date();
                  setConvDay(
                    `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, "0")}-${String(
                      d.getDate()
                    ).padStart(2, "0")}`
                  );
                }}
              >
                今天
              </Button>
              <Button
                variant="outline"
                size="sm"
                className="h-8 text-xs px-2"
                onClick={() => {
                  const d = new Date(Date.now() - 86400000);
                  setConvDay(
                    `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, "0")}-${String(
                      d.getDate()
                    ).padStart(2, "0")}`
                  );
                }}
              >
                昨天
              </Button>
              <Button
                variant="outline"
                size="sm"
                className="h-8 text-xs px-2"
                onClick={() => setConvDay("")}
              >
                全部
              </Button>
              <Input
                type="date"
                value={convDay}
                onChange={(e) => setConvDay(e.target.value)}
                className="h-8 w-36 text-xs"
              />
              {conversations.length > 0 && (
                <Button variant="ghost" size="sm" onClick={clearConversations}>
                  清空
                </Button>
              )}
            </div>
          </CardHeader>
          <CardContent className="flex flex-col gap-2 max-h-80 overflow-y-auto">
            {conversations.length === 0 ? (
              <p className="text-xs text-muted-foreground py-4">暂无对话记录</p>
            ) : (
              conversations.slice(0, 20).map((c) => (
                <div key={c.id} className="rounded-lg border border-border p-3 flex flex-col gap-1 text-xs">
                  <div className="flex items-center justify-between text-[11px] text-muted-foreground">
                    <span>{c.skill_name || "伴学对话"}</span>
                    <span>{c.created_at ? c.created_at.slice(0, 16).replace("T", " ") : ""}</span>
                  </div>
                  <p>
                    <span className="font-medium text-foreground">孩子：</span>
                    {c.user_text}
                  </p>
                  <p className="text-muted-foreground">
                    <span className="font-medium text-primary">芽米：</span>
                    {c.assistant_text}
                  </p>
                </div>
              ))
            )}
          </CardContent>
        </Card>
      </div>

      {/* Unit Exam Modal */}
      <Dialog open={examOpen} onOpenChange={setExamOpen}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>录入单元测验卷</DialogTitle>
            <DialogDescription>
              录入分数与错题薄弱点后，将自动更新单元掌握度并生成次日巩固题。
            </DialogDescription>
          </DialogHeader>
          <form onSubmit={handleAddExam} className="flex flex-col gap-4">
            <div className="grid grid-cols-3 gap-3">
              <div className="flex flex-col gap-1.5">
                <Label>学科</Label>
                <Select value={examSubject} onValueChange={setExamSubject}>
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectGroup>
                      {SUBJECT_NAMES.map((s) => (
                        <SelectItem key={s} value={s}>
                          {s}
                        </SelectItem>
                      ))}
                    </SelectGroup>
                  </SelectContent>
                </Select>
              </div>
              <div className="flex flex-col gap-1.5">
                <Label htmlFor="exam-unit">单元号</Label>
                <Input
                  id="exam-unit"
                  type="number"
                  min={1}
                  max={12}
                  value={examUnit}
                  onChange={(e) => setExamUnit(e.target.value)}
                />
              </div>
              <div className="flex flex-col gap-1.5">
                <Label htmlFor="exam-score">得分</Label>
                <Input
                  id="exam-score"
                  type="number"
                  min={0}
                  max={100}
                  placeholder="如 92"
                  value={examScore}
                  onChange={(e) => setExamScore(e.target.value)}
                />
              </div>
            </div>
            <div className="flex flex-col gap-1.5">
              <Label htmlFor="exam-weak">薄弱点 / 错题知识点（逗号分隔）</Label>
              <Input
                id="exam-weak"
                value={examWeakPoints}
                onChange={(e) => setExamWeakPoints(e.target.value)}
                placeholder="例如：三位数乘两位数进位、应用题单位换算"
              />
            </div>
            <div className="flex flex-col gap-1.5">
              <Label htmlFor="exam-summary">卷面点评（可选）</Label>
              <Textarea
                id="exam-summary"
                value={examSummary}
                onChange={(e) => setExamSummary(e.target.value)}
                placeholder="例如：计算基础扎实，应用题审题需再细心"
              />
            </div>
            <div className="flex justify-end gap-2">
              <Button type="button" variant="outline" onClick={() => setExamOpen(false)}>
                取消
              </Button>
              <Button type="submit" disabled={examSaving}>
                {examSaving ? "保存中..." : "保存记录"}
              </Button>
            </div>
          </form>
        </DialogContent>
      </Dialog>

      {/* Praise Modal */}
      <Dialog open={praiseOpen} onOpenChange={setPraiseOpen}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>补录教师表扬</DialogTitle>
            <DialogDescription>记录老师的点名表扬或课堂亮点，鼓励孩子保持好习惯。</DialogDescription>
          </DialogHeader>
          <form onSubmit={handleAddPraise} className="flex flex-col gap-4">
            <div className="grid grid-cols-2 gap-3">
              <div className="flex flex-col gap-1.5">
                <Label>学科</Label>
                <Select value={praiseSubject} onValueChange={setPraiseSubject}>
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectGroup>
                      {["综合", ...SUBJECT_NAMES].map((s) => (
                        <SelectItem key={s} value={s}>
                          {s}
                        </SelectItem>
                      ))}
                    </SelectGroup>
                  </SelectContent>
                </Select>
              </div>
              <div className="flex flex-col gap-1.5">
                <Label htmlFor="praise-teacher">老师称呼</Label>
                <Input
                  id="praise-teacher"
                  value={praiseTeacher}
                  onChange={(e) => setPraiseTeacher(e.target.value)}
                  placeholder="例如：王老师"
                />
              </div>
            </div>
            <div className="flex flex-col gap-1.5">
              <Label htmlFor="praise-title">表扬主题</Label>
              <Input
                id="praise-title"
                value={praiseTitle}
                onChange={(e) => setPraiseTitle(e.target.value)}
                placeholder="例如：朗读流利、字迹工整"
                required
              />
            </div>
            <div className="flex flex-col gap-1.5">
              <Label htmlFor="praise-content">详细说明</Label>
              <Textarea
                id="praise-content"
                value={praiseContent}
                onChange={(e) => setPraiseContent(e.target.value)}
                placeholder="老师在班级群表扬..."
              />
            </div>
            <div className="flex justify-end gap-2">
              <Button type="button" variant="outline" onClick={() => setPraiseOpen(false)}>
                取消
              </Button>
              <Button type="submit" disabled={praiseSaving}>
                {praiseSaving ? "保存中..." : "保存表扬"}
              </Button>
            </div>
          </form>
        </DialogContent>
      </Dialog>
    </div>
  );
}
