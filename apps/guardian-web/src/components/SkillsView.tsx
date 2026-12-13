import { useEffect, useState } from "react";
import { RefreshCw, Sparkles } from "lucide-react";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Switch } from "@/components/ui/switch";
import { Label } from "@/components/ui/label";
import { Textarea } from "@/components/ui/textarea";
import { apiFetch, type SkillItem } from "@/lib/api";
import { cn } from "@/lib/utils";

interface SkillsViewProps {
  studentId: string;
  studentName: string;
  skills: SkillItem[];
  loading: boolean;
  onRefresh: () => Promise<void>;
  onToast: (msg: string, tone?: "ok" | "err") => void;
}

interface Dictation {
  session_id: string;
  title: string;
  status: string;
  word_count: number;
  received_at?: string | null;
  delivered_at?: string | null;
  device_online: boolean;
  words: { word: string; skipped: boolean }[];
}

function dictationStatus(session: Dictation): string {
  if (session.status === "completed") return "已核对";
  if (session.status === "cancelled") return "已取消";
  if (session.status === "self_check") return "待核对错词";
  if (session.status === "replaced") return "已被新听写替换";
  if (session.received_at) return "听写进行中";
  if (session.delivered_at) return "桌宠已接收";
  return session.device_online ? "等待桌宠接收" : "已排队，等待桌宠上线";
}

export function SkillsView({
  studentId,
  studentName,
  skills,
  loading,
  onRefresh,
  onToast,
}: SkillsViewProps) {
  const [dictations, setDictations] = useState<Dictation[]>([]);
  const [dictationError, setDictationError] = useState("");
  const [utterance, setUtterance] = useState("");
  const [busy, setBusy] = useState(false);
  const [missed, setMissed] = useState<string[]>([]);
  const dictationPath = `/v1/guardian/students/${encodeURIComponent(studentId)}/dictations`;
  const latestDictation = dictations[0];
  const pendingCheck = dictations.find((session) => session.status === "self_check");
  const dictationEnabled = skills.some((skill) => skill.name === "voice-dictation" && skill.enabled);

  useEffect(() => {
    setMissed([]);
  }, [pendingCheck?.session_id]);

  useEffect(() => {
    const request = new AbortController();
    apiFetch<Dictation[]>(dictationPath, { signal: request.signal })
      .then(setDictations)
      .catch((err) => {
        if (!request.signal.aborted) setDictationError(err instanceof Error ? err.message : "读取听写失败");
      });
    return () => request.abort();
  }, [dictationPath]);

  async function refreshDictations() {
    try {
      setDictations(await apiFetch<Dictation[]>(dictationPath));
      setDictationError("");
    } catch (err) {
      setDictationError(err instanceof Error ? err.message : "读取听写失败");
    }
  }

  async function createDictation(event: React.FormEvent) {
    event.preventDefault();
    setBusy(true);
    try {
      const result = await apiFetch<{ found: boolean; spoken_text: string }>("/v1/guardian/dictation/natural", {
        method: "POST",
        body: JSON.stringify({ student_id: studentId, utterance: utterance.trim() }),
      });
      if (!result.found) {
        onToast(result.spoken_text, "err");
        return;
      }
      setUtterance("");
      setMissed([]);
      onToast("听写已创建，可刷新查看桌宠回执");
      await refreshDictations();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "创建听写失败", "err");
    } finally {
      setBusy(false);
    }
  }

  async function checkDictation() {
    if (!pendingCheck) return;
    setBusy(true);
    try {
      const result = await apiFetch<{ queued_review_words: string[] }>(
        `/v1/guardian/dictation/${encodeURIComponent(pendingCheck.session_id)}/self-check`, {
          method: "POST",
          body: JSON.stringify({ missed_words: missed }),
        }
      );
      setMissed([]);
      onToast(`听写已核对，${result.queued_review_words.length} 词加入次日巩固`);
      await refreshDictations();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "核对听写失败", "err");
    } finally {
      setBusy(false);
    }
  }

  async function toggleSkill(skill: SkillItem, nextEnabled: boolean) {
    try {
      await apiFetch(`/v1/guardian/students/${studentId}/skills/${skill.name}`, {
        method: "PATCH",
        body: JSON.stringify({ enabled: nextEnabled }),
      });
      onToast(`${skill.title_cn} 已${nextEnabled ? "开启" : "关闭"}`);
      await onRefresh();
    } catch (err) {
      onToast(err instanceof Error ? err.message : "切换失败", "err");
    }
  }

  const enabledCount = skills.filter((s) => s.enabled).length;

  return (
    <div className="flex flex-col gap-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-col gap-1">
          <div className="flex items-center gap-2">
            <h1 className="text-xl font-semibold tracking-tight">技能管理</h1>
            <Badge variant="accent">
              已启用 {enabledCount}/{skills.length}
            </Badge>
          </div>
          <p className="text-xs text-muted-foreground">
            为「{studentName}」独立启停 AI 伴学技能，实时同步至 Mosaico 桌宠。
          </p>
        </div>
        <Button variant="outline" size="sm" onClick={() => { void onRefresh(); void refreshDictations(); }} disabled={loading}>
          <RefreshCw className={cn("size-3.5", loading && "animate-spin")} />
          刷新
        </Button>
      </div>

      {skills.length === 0 ? (
        <Card>
          <CardContent className="py-12 text-center text-sm text-muted-foreground">
            暂无可配置的技能项
          </CardContent>
        </Card>
      ) : (
        <div className="grid grid-cols-1 md:grid-cols-2 gap-4">
          {skills.map((skill) => (
            <Card key={skill.name} className="flex flex-col justify-between">
              <CardHeader className="flex-row items-start justify-between gap-4 space-y-0">
                <div className="flex flex-col gap-1.5">
                  <CardTitle className="flex items-center gap-2">
                    <Sparkles className="size-4 text-primary shrink-0" />
                    {skill.title_cn}
                  </CardTitle>
                  <CardDescription>{skill.summary_cn || skill.description}</CardDescription>
                </div>
                <Switch
                  checked={skill.enabled}
                  onCheckedChange={(checked) => toggleSkill(skill, checked)}
                  aria-label={`开关 ${skill.title_cn}`}
                />
              </CardHeader>
              <CardContent className="pt-0 flex items-center justify-between gap-2">
                <span className="text-xs text-muted-foreground">
                  已调用 {skill.invocation_count ?? 0} 次
                </span>
                <Badge variant={skill.enabled ? "success" : "outline"} className="shrink-0">
                  {skill.enabled ? "已启用" : "已停用"}
                </Badge>
              </CardContent>
            </Card>
          ))}
        </div>
      )}
      <Card>
        <CardHeader>
          <CardTitle>听写</CardTitle>
          <CardDescription>录入教材范围或词表，下发给当前孩子的桌宠。</CardDescription>
        </CardHeader>
        <CardContent className="flex flex-col gap-4">
          <form className="flex flex-col items-start gap-2" onSubmit={createDictation}>
            <Label htmlFor="dictation-utterance">听写内容</Label>
            <Textarea id="dictation-utterance" placeholder="听写：观察、空隙、叶柄" value={utterance}
                      onChange={(event) => setUtterance(event.target.value)} />
            <Button type="submit" disabled={busy || !dictationEnabled || utterance.trim().length < 2}>布置听写</Button>
          </form>
          {dictationError && <p className="text-sm text-destructive" role="alert">{dictationError}</p>}
          {latestDictation && (
            <div className="flex flex-col items-start gap-2">
              <div className="flex flex-wrap items-center gap-2 text-sm">
                <span>{latestDictation.title} · {latestDictation.word_count} 词</span>
                <Badge variant="outline">{dictationStatus(latestDictation)}</Badge>
              </div>
            </div>
          )}
          {pendingCheck && (
            <fieldset className="flex flex-col items-start gap-2" key={pendingCheck.session_id}>
              <legend className="mb-2 text-sm">核对「{pendingCheck.title}」错词，跳过的词会自动加入巩固</legend>
              {pendingCheck.words.map(({ word, skipped }, index) => (
                <label className="flex items-center gap-2 text-sm" key={`${index}:${word}`}>
                  <input type="checkbox" checked={skipped || missed.includes(word)} disabled={skipped || busy}
                         onChange={(event) => setMissed((prev) => event.target.checked
                           ? [...prev, word] : prev.filter((item) => item !== word))} />
                  {word}
                </label>
              ))}
              <Button onClick={checkDictation} disabled={busy}>确认错词</Button>
            </fieldset>
          )}
        </CardContent>
      </Card>
    </div>
  );
}
