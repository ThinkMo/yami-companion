import { RefreshCw, Sparkles } from "lucide-react";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Switch } from "@/components/ui/switch";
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

export function SkillsView({
  studentId,
  studentName,
  skills,
  loading,
  onRefresh,
  onToast,
}: SkillsViewProps) {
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
        <Button variant="outline" size="sm" onClick={onRefresh} disabled={loading}>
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
    </div>
  );
}
