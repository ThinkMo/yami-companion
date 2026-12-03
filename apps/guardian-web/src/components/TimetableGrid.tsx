import { useMemo, useState } from "react";
import { Camera, Plus, Save, Trash2 } from "lucide-react";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { cn } from "@/lib/utils";

const DAYS = [
  { key: "1", label: "周一" },
  { key: "2", label: "周二" },
  { key: "3", label: "周三" },
  { key: "4", label: "周四" },
  { key: "5", label: "周五" },
];

const QUICK_SUBJECTS = [
  "语文",
  "数学",
  "英语",
  "科学",
  "体育",
  "音乐",
  "美术",
  "道法",
  "信息",
  "劳动",
  "班会",
  "阅读",
];

function subjectCellStyle(subject: string): string {
  const s = subject.trim();
  if (!s) return "bg-card text-muted-foreground border-dashed border-border hover:border-primary/50";
  if (s.includes("语文") || s.includes("阅读") || s.includes("作文"))
    return "bg-amber-50/90 text-amber-900 border-amber-200/80";
  if (s.includes("数学") || s.includes("奥数") || s.includes("思维"))
    return "bg-blue-50/90 text-blue-900 border-blue-200/80";
  if (s.includes("英语") || s.includes("外语"))
    return "bg-indigo-50/90 text-indigo-900 border-indigo-200/80";
  if (s.includes("科学") || s.includes("实验") || s.includes("信息"))
    return "bg-emerald-50/90 text-emerald-900 border-emerald-200/80";
  if (s.includes("体育") || s.includes("运动") || s.includes("游泳"))
    return "bg-rose-50/90 text-rose-900 border-rose-200/80";
  if (s.includes("美术") || s.includes("音乐") || s.includes("书法"))
    return "bg-purple-50/90 text-purple-900 border-purple-200/80";
  return "bg-zinc-100/90 text-zinc-800 border-zinc-200";
}

interface TimetableGridProps {
  schedule: Record<string, string[]>;
  ocrLoading: boolean;
  saving: boolean;
  onChange: (next: Record<string, string[]>) => void;
  onSave: () => Promise<void>;
  onUploadPhoto: (file: File) => Promise<void>;
}

export function TimetableGrid({
  schedule,
  ocrLoading,
  saving,
  onChange,
  onSave,
  onUploadPhoto,
}: TimetableGridProps) {
  const [extraPeriods, setExtraPeriods] = useState(0);
  const [editingCell, setEditingCell] = useState<{ day: string; idx: number } | null>(null);
  const [draftVal, setDraftVal] = useState("");

  const todayWeekday = useMemo(() => {
    const jsDay = new Date().getDay();
    return jsDay >= 1 && jsDay <= 5 ? String(jsDay) : "";
  }, []);

  const periodCount = useMemo(() => {
    let maxLen = 6;
    for (const d of DAYS) {
      const len = (schedule[d.key] || []).length;
      if (len > maxLen) maxLen = len;
    }
    return Math.min(8, maxLen + extraPeriods);
  }, [schedule, extraPeriods]);

  function setCell(day: string, idx: number, val: string) {
    const cur = [...(schedule[day] || [])];
    while (cur.length <= idx) cur.push("");
    cur[idx] = val.trim();
    // Trim trailing empties
    while (cur.length > 0 && !cur[cur.length - 1]) cur.pop();
    onChange({ ...schedule, [day]: cur });
  }

  function openCell(day: string, idx: number) {
    const cur = (schedule[day] || [])[idx] || "";
    setEditingCell({ day, idx });
    setDraftVal(cur);
  }

  function commitCell(val: string) {
    if (!editingCell) return;
    setCell(editingCell.day, editingCell.idx, val);
    setEditingCell(null);
  }

  function clearAll() {
    if (!window.confirm("确定清空整张课程表？")) return;
    onChange({ "1": [], "2": [], "3": [], "4": [], "5": [] });
  }

  const periods = Array.from({ length: periodCount }, (_, i) => i);

  return (
    <Card>
      <CardHeader className="flex-row flex-wrap items-center justify-between gap-3 space-y-0">
        <div className="flex flex-col gap-1">
          <CardTitle>每周课程表</CardTitle>
          <CardDescription>
            点击任意格子选择或输入学科，也支持拍照/上传纸质课表一键识别填入
          </CardDescription>
        </div>
        <div className="flex flex-wrap items-center gap-2">
          <label className="inline-flex">
            <input
              type="file"
              accept="image/*"
              capture="environment"
              className="hidden"
              disabled={ocrLoading}
              onChange={(e) => {
                const f = e.target.files?.[0];
                if (f) onUploadPhoto(f);
                e.target.value = "";
              }}
            />
            <Button type="button" variant="outline" size="sm" asChild>
              <span>
                <Camera className="size-3.5" />
                {ocrLoading ? "识别中..." : "拍照识别课表"}
              </span>
            </Button>
          </label>
          {periodCount < 8 && (
            <Button
              type="button"
              variant="outline"
              size="sm"
              onClick={() => setExtraPeriods((p) => p + 1)}
            >
              <Plus className="size-3.5" />
              加一节
            </Button>
          )}
          <Button type="button" variant="ghost" size="sm" onClick={clearAll}>
            <Trash2 className="size-3.5" />
            清空
          </Button>
          <Button type="button" size="sm" onClick={onSave} disabled={saving}>
            <Save className="size-3.5" />
            {saving ? "保存中..." : "保存课表"}
          </Button>
        </div>
      </CardHeader>

      <CardContent className="flex flex-col gap-3">
        {/* Classic 2D School Timetable Matrix */}
        <div className="overflow-x-auto rounded-xl border border-border">
          <table className="w-full min-w-[540px] border-collapse text-center">
            <thead>
              <tr className="bg-muted/60 border-b border-border">
                <th className="w-20 py-2.5 px-2 text-xs font-medium text-muted-foreground border-r border-border">
                  节次
                </th>
                {DAYS.map((d) => {
                  const isToday = d.key === todayWeekday;
                  return (
                    <th
                      key={d.key}
                      className={cn(
                        "py-2.5 px-2 text-xs font-semibold border-r last:border-r-0 border-border",
                        isToday ? "bg-accent text-accent-foreground" : "text-foreground"
                      )}
                    >
                      {d.label}
                      {isToday && (
                        <span className="ml-1 rounded bg-primary/15 px-1 py-0.5 text-[10px] font-medium text-primary">
                          今日
                        </span>
                      )}
                    </th>
                  );
                })}
              </tr>
            </thead>
            <tbody>
              {periods.map((idx) => (
                <>
                  {idx === 4 && (
                    <tr key="noon-break" className="bg-muted/30 border-b border-border">
                      <td
                        colSpan={6}
                        className="py-1 text-[11px] font-medium tracking-widest text-muted-foreground"
                      >
                        — 午休 —
                      </td>
                    </tr>
                  )}
                  <tr key={idx} className="border-b last:border-b-0 border-border">
                    <td className="py-2 px-2 text-xs font-medium text-muted-foreground bg-muted/20 border-r border-border">
                      <div>第 {idx + 1} 节</div>
                      <div className="text-[10px] opacity-70">{idx < 4 ? "上午" : "下午"}</div>
                    </td>
                    {DAYS.map((d) => {
                      const val = (schedule[d.key] || [])[idx] || "";
                      const isEditing = editingCell?.day === d.key && editingCell?.idx === idx;
                      const isToday = d.key === todayWeekday;
                      return (
                        <td
                          key={d.key}
                          className={cn(
                            "p-1.5 border-r last:border-r-0 border-border align-middle",
                            isToday && "bg-accent/15"
                          )}
                        >
                          {isEditing ? (
                            <Input
                              autoFocus
                              value={draftVal}
                              onChange={(e) => setDraftVal(e.target.value)}
                              onKeyDown={(e) => {
                                if (e.key === "Enter") {
                                  e.preventDefault();
                                  commitCell(draftVal);
                                } else if (e.key === "Escape") {
                                  setEditingCell(null);
                                }
                              }}
                              onBlur={() => commitCell(draftVal)}
                              placeholder="输入学科"
                              className="h-8 text-xs text-center px-1.5"
                            />
                          ) : (
                            <button
                              type="button"
                              onClick={() => openCell(d.key, idx)}
                              className={cn(
                                "w-full h-9 rounded-lg border text-xs font-medium transition-colors flex items-center justify-center px-1.5 cursor-pointer",
                                subjectCellStyle(val)
                              )}
                            >
                              {val || "+"}
                            </button>
                          )}
                        </td>
                      );
                    })}
                  </tr>
                </>
              ))}
            </tbody>
          </table>
        </div>

        {/* Quick Subject Palette when editing a cell */}
        {editingCell && (
          <div className="rounded-lg border border-border bg-muted/30 p-2.5 flex flex-wrap items-center gap-1.5">
            <span className="text-xs text-muted-foreground mr-1">
              快捷填入（{DAYS.find((d) => d.key === editingCell.day)?.label} · 第
              {editingCell.idx + 1}节）：
            </span>
            {QUICK_SUBJECTS.map((subj) => (
              <button
                key={subj}
                type="button"
                onMouseDown={(e) => {
                  e.preventDefault();
                  commitCell(subj);
                }}
                className={cn(
                  "rounded-md border px-2 py-1 text-xs font-medium cursor-pointer transition-opacity hover:opacity-85",
                  subjectCellStyle(subj)
                )}
              >
                {subj}
              </button>
            ))}
            <button
              type="button"
              onMouseDown={(e) => {
                e.preventDefault();
                commitCell("");
              }}
              className="rounded-md border border-border bg-card px-2 py-1 text-xs text-muted-foreground hover:text-destructive cursor-pointer"
            >
              清空此格
            </button>
          </div>
        )}
      </CardContent>
    </Card>
  );
}
