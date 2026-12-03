import { useCallback, useEffect, useState } from "react";
import {
  CalendarCheck2,
  HelpCircle,
  Layers,
  LogOut,
  Settings,
  Sparkles,
  TrendingUp,
  User,
} from "lucide-react";
import { AuthScreen } from "@/components/AuthScreen";
import { GrowthView } from "@/components/GrowthView";
import { SettingsView } from "@/components/SettingsView";
import { SkillsView } from "@/components/SkillsView";
import { TodayView } from "@/components/TodayView";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogHeader,
  DialogTitle,
} from "@/components/ui/dialog";
import {
  Select,
  SelectContent,
  SelectGroup,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import {
  ApiError,
  apiFetch,
  getStudentId,
  setStoredAuth,
  type CustomTaskItem,
  type GrowthAnalytics,
  type PetSummary,
  type SkillItem,
  type Student,
  type TodayResponse,
} from "@/lib/api";
import { cn } from "@/lib/utils";

type NavTab = "today" | "growth" | "skills" | "settings";
const VALID_TABS: NavTab[] = ["today", "growth", "skills", "settings"];
const VALID_SETTINGS_TABS = ["profile", "schedule", "devices", "pet", "backend"] as const;
type SettingsSubTab = (typeof VALID_SETTINGS_TABS)[number];

const STUDENT_STORAGE_KEY = "yami_guardian_selected_student";

function parseHashRoute(): { tab: NavTab; settingsSub: SettingsSubTab } {
  const raw = (window.location.hash || "").replace(/^#\/?/, "");
  const [first, second] = raw.split("/");
  const tab: NavTab = VALID_TABS.includes(first as NavTab) ? (first as NavTab) : "today";
  const settingsSub: SettingsSubTab = VALID_SETTINGS_TABS.includes(second as SettingsSubTab)
    ? (second as SettingsSubTab)
    : "profile";
  return { tab, settingsSub };
}

function writeHashRoute(tab: NavTab, settingsSub?: SettingsSubTab) {
  const next = tab === "settings" ? `#/settings/${settingsSub || "profile"}` : `#/${tab}`;
  if (window.location.hash !== next) {
    window.history.replaceState(null, "", next);
  }
}

const NAV_ITEMS: Array<{ key: NavTab; label: string; icon: typeof CalendarCheck2 }> = [
  { key: "today", label: "今日", icon: CalendarCheck2 },
  { key: "growth", label: "成长", icon: TrendingUp },
  { key: "skills", label: "技能", icon: Layers },
  { key: "settings", label: "设置", icon: Settings },
];

function todayIso(): string {
  const d = new Date();
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, "0")}-${String(
    d.getDate()
  ).padStart(2, "0")}`;
}

export function App() {
  const [booting, setBooting] = useState(true);
  const [needsAuth, setNeedsAuth] = useState(false);
  const [accountName, setAccountName] = useState("家长");

  const initialRoute = parseHashRoute();
  const [tab, setTabState] = useState<NavTab>(initialRoute.tab);
  const [settingsSubTab, setSettingsSubTabState] = useState<SettingsSubTab>(
    initialRoute.settingsSub
  );
  const [students, setStudents] = useState<Student[]>([]);
  const [studentId, setStudentIdState] = useState<string>(() => {
    try {
      return localStorage.getItem(STUDENT_STORAGE_KEY) || "";
    } catch {
      return "";
    }
  });
  const [selectedDate, setSelectedDate] = useState<string>("");

  const setStudentId = useCallback((updater: string | ((prev: string) => string)) => {
    setStudentIdState((prev) => {
      const next = typeof updater === "function" ? updater(prev) : updater;
      try {
        if (next) localStorage.setItem(STUDENT_STORAGE_KEY, next);
      } catch {
        // ignore
      }
      return next;
    });
  }, []);

  const setTab = useCallback(
    (next: NavTab) => {
      setTabState(next);
      writeHashRoute(next, settingsSubTab);
    },
    [settingsSubTab]
  );

  const setSettingsSubTab = useCallback((next: SettingsSubTab) => {
    setSettingsSubTabState(next);
    writeHashRoute("settings", next);
  }, []);

  useEffect(() => {
    const onHash = () => {
      const parsed = parseHashRoute();
      setTabState(parsed.tab);
      setSettingsSubTabState(parsed.settingsSub);
    };
    window.addEventListener("hashchange", onHash);
    return () => window.removeEventListener("hashchange", onHash);
  }, []);

  const [today, setToday] = useState<TodayResponse | null>(null);
  const [customTasks, setCustomTasks] = useState<CustomTaskItem[]>([]);
  const [pet, setPet] = useState<PetSummary | null>(null);
  const [activeDates, setActiveDates] = useState<string[]>([]);
  const [analytics, setAnalytics] = useState<GrowthAnalytics | null>(null);
  const [skills, setSkills] = useState<SkillItem[]>([]);
  const [loading, setLoading] = useState(false);

  const [helpOpen, setHelpOpen] = useState(false);
  const [toast, setToast] = useState<{ msg: string; tone: "ok" | "err" } | null>(null);

  const showToast = useCallback((msg: string, tone: "ok" | "err" = "ok") => {
    setToast({ msg, tone });
    window.setTimeout(() => {
      setToast((prev) => (prev?.msg === msg ? null : prev));
    }, 3000);
  }, []);

  const loadStudents = useCallback(async () => {
    const list = await apiFetch<Student[]>("/v1/guardian/students");
    setStudents(list);
    setStudentId((prev) => {
      if (prev && list.some((s) => getStudentId(s) === prev)) return prev;
      return getStudentId(list[0]);
    });
    return list;
  }, []);

  const bootstrap = useCallback(async () => {
    setBooting(true);
    try {
      try {
        const me = await apiFetch<{
          user?: { account?: string; display_name?: string };
          family?: { id?: string };
        }>("/v1/auth/me");
        const label = me?.user?.display_name || me?.user?.account;
        if (label) setAccountName(label);
      } catch (e) {
        if (e instanceof ApiError && e.status === 401) {
          // Check if local dev/workbuddy mode allows direct access
          try {
            const list = await apiFetch<Student[]>("/v1/guardian/students");
            setStudents(list);
            setStudentId(getStudentId(list[0]));
            setNeedsAuth(false);
            setBooting(false);
            return;
          } catch {
            setNeedsAuth(true);
            setBooting(false);
            return;
          }
        }
      }
      await loadStudents();
      setNeedsAuth(false);
    } catch (e) {
      if (e instanceof ApiError && e.status === 401) {
        setNeedsAuth(true);
      }
    } finally {
      setBooting(false);
    }
  }, [loadStudents]);

  useEffect(() => {
    bootstrap();
  }, [bootstrap]);

  const loadToday = useCallback(async () => {
    if (!studentId) return;
    setLoading(true);
    try {
      const qs = selectedDate ? `?target_date=${encodeURIComponent(selectedDate)}` : "";
      const [res, ctRes, petRes] = await Promise.all([
        apiFetch<TodayResponse>(`/v1/guardian/students/${studentId}/today${qs}`),
        apiFetch<CustomTaskItem[]>(`/v1/guardian/students/${studentId}/custom-tasks`).catch(
          () => []
        ),
        apiFetch<{ pet?: PetSummary } | PetSummary>(
          `/v1/guardian/students/${studentId}/pet`
        ).catch(() => null),
      ]);
      setToday(res);
      setCustomTasks(Array.isArray(ctRes) ? ctRes : []);
      setPet(petRes && "pet" in petRes && petRes.pet ? petRes.pet : (petRes as PetSummary | null));
      const monthParam = (selectedDate || res?.today_date || todayIso()).slice(0, 7);
      const calRes = await apiFetch<GrowthAnalytics>(
        `/v1/guardian/students/${studentId}/growth/analytics?month=${encodeURIComponent(monthParam)}`
      ).catch(() => null);
      if (calRes?.monthly_calendar?.days) {
        setActiveDates(
          calRes.monthly_calendar.days
            .filter((d) => (d.homework_total || 0) > 0 || d.has_activity)
            .map((d) => d.date)
        );
      }
    } catch (e) {
      showToast(e instanceof Error ? e.message : "加载今日数据失败", "err");
    } finally {
      setLoading(false);
    }
  }, [studentId, selectedDate, showToast]);

  const loadGrowth = useCallback(async () => {
    if (!studentId) return;
    setLoading(true);
    try {
      const res = await apiFetch<GrowthAnalytics>(
        `/v1/guardian/students/${studentId}/growth/analytics`
      );
      setAnalytics(res);
    } catch (e) {
      showToast(e instanceof Error ? e.message : "加载成长数据失败", "err");
    } finally {
      setLoading(false);
    }
  }, [studentId, showToast]);

  const loadSkills = useCallback(async () => {
    if (!studentId) return;
    setLoading(true);
    try {
      const res = await apiFetch<{ skills?: SkillItem[] } | SkillItem[]>(
        `/v1/guardian/students/${studentId}/skills`
      );
      setSkills(Array.isArray(res) ? res : res.skills || []);
    } catch (e) {
      showToast(e instanceof Error ? e.message : "加载技能列表失败", "err");
    } finally {
      setLoading(false);
    }
  }, [studentId, showToast]);

  useEffect(() => {
    if (!studentId || needsAuth) return;
    if (tab === "today") loadToday();
    else if (tab === "growth") loadGrowth();
    else if (tab === "skills") loadSkills();
  }, [tab, studentId, selectedDate, needsAuth, loadToday, loadGrowth, loadSkills]);

  async function handleLogout() {
    try {
      await apiFetch("/v1/auth/logout", { method: "POST" });
    } catch {
      // ignore
    }
    setStoredAuth(null);
    setNeedsAuth(true);
  }

  if (booting) {
    return (
      <div className="min-h-screen flex items-center justify-center bg-background text-sm text-muted-foreground">
        正在加载芽米家长端...
      </div>
    );
  }

  if (needsAuth) {
    return <AuthScreen onSuccess={bootstrap} />;
  }

  const currentStudent = students.find((s) => getStudentId(s) === studentId) || null;
  const activeStudentId = getStudentId(currentStudent);

  return (
    <div className="min-h-screen flex flex-col bg-background text-foreground">
      {/* Top Bar */}
      <header className="sticky top-0 z-30 h-14 border-b border-border bg-card/95 backdrop-blur px-4 lg:px-6 flex items-center justify-between gap-3">
        <div className="flex items-center gap-2.5">
          <div className="size-8 rounded-lg bg-primary text-primary-foreground flex items-center justify-center shadow-xs">
            <Sparkles className="size-4" />
          </div>
          <span className="font-semibold text-sm tracking-tight">芽米 · 家长端</span>
        </div>

        <div className="flex items-center gap-2">
          {students.length > 0 && (
            <Select
              value={studentId}
              onValueChange={(val) => {
                setStudentId(val);
                setSelectedDate("");
              }}
            >
              <SelectTrigger className="w-[148px] h-8 text-xs">
                <SelectValue placeholder="选择孩子" />
              </SelectTrigger>
              <SelectContent>
                <SelectGroup>
                  {students.map((s) => {
                    const sid = getStudentId(s);
                    return (
                      <SelectItem key={sid} value={sid}>
                        {s.name} · {s.grade}年级
                      </SelectItem>
                    );
                  })}
                </SelectGroup>
              </SelectContent>
            </Select>
          )}

          <Badge variant="outline" className="hidden sm:inline-flex h-8 px-2.5 gap-1.5">
            <User className="size-3.5 text-muted-foreground" />
            {accountName}
          </Badge>

          <Button variant="ghost" size="icon" className="size-8" onClick={() => setHelpOpen(true)} title="使用说明">
            <HelpCircle className="size-4" />
          </Button>

          <Button variant="ghost" size="icon" className="size-8" onClick={handleLogout} title="退出登录">
            <LogOut className="size-4" />
          </Button>
        </div>
      </header>

      {/* Body Shell */}
      <div className="flex-1 flex">
        {/* Desktop Sidebar */}
        <aside className="hidden md:flex w-52 shrink-0 border-r border-border bg-card flex-col p-3 gap-1">
          {NAV_ITEMS.map((item) => {
            const Icon = item.icon;
            const active = tab === item.key;
            return (
              <button
                key={item.key}
                type="button"
                onClick={() => setTab(item.key)}
                className={cn(
                  "flex items-center gap-2.5 rounded-lg px-3 py-2 text-sm font-medium transition-colors cursor-pointer text-left",
                  active
                    ? "bg-accent text-accent-foreground"
                    : "text-muted-foreground hover:bg-secondary hover:text-foreground"
                )}
              >
                <Icon className="size-4 shrink-0" />
                {item.label}
              </button>
            );
          })}
        </aside>

        {/* Main Content Area */}
        <main className="flex-1 min-w-0 p-4 pb-20 md:p-6 md:pb-8 max-w-6xl w-full mx-auto">
          {!currentStudent ? (
            <div className="rounded-xl border border-dashed border-border p-12 text-center text-sm text-muted-foreground">
              暂无学生档案，请前往「设置」添加孩子。
            </div>
          ) : tab === "today" ? (
            <TodayView
              studentId={activeStudentId}
              today={today}
              customTasks={customTasks}
              pet={pet}
              activeDates={activeDates}
              selectedDate={selectedDate}
              loading={loading}
              onSelectDate={setSelectedDate}
              onRefresh={loadToday}
              onToast={showToast}
            />
          ) : tab === "growth" ? (
            <GrowthView
              studentId={activeStudentId}
              studentName={currentStudent.name}
              analytics={analytics}
              loading={loading}
              onRefresh={loadGrowth}
              onToast={showToast}
            />
          ) : tab === "skills" ? (
            <SkillsView
              studentId={activeStudentId}
              studentName={currentStudent.name}
              skills={skills}
              loading={loading}
              onRefresh={loadSkills}
              onToast={showToast}
            />
          ) : (
            <SettingsView
              student={currentStudent}
              students={students}
              activeSubTab={settingsSubTab}
              onSubTabChange={(sub) => setSettingsSubTab(sub as SettingsSubTab)}
              onRefreshStudents={loadStudents}
              onToast={showToast}
            />
          )}
        </main>
      </div>

      {/* Mobile Bottom Nav */}
      <nav className="md:hidden fixed bottom-0 inset-x-0 z-30 h-14 border-t border-border bg-card/95 backdrop-blur grid grid-cols-4">
        {NAV_ITEMS.map((item) => {
          const Icon = item.icon;
          const active = tab === item.key;
          return (
            <button
              key={item.key}
              type="button"
              onClick={() => setTab(item.key)}
              className={cn(
                "flex flex-col items-center justify-center gap-0.5 text-[11px] font-medium cursor-pointer",
                active ? "text-primary" : "text-muted-foreground"
              )}
            >
              <Icon className="size-4" />
              {item.label}
            </button>
          );
        })}
      </nav>

      {/* Toast */}
      {toast && (
        <div
          className={cn(
            "fixed bottom-16 md:bottom-6 right-4 z-50 rounded-lg border px-4 py-2.5 text-xs font-medium shadow-md",
            toast.tone === "err"
              ? "bg-red-50 border-red-200 text-destructive"
              : "bg-card border-border text-foreground"
          )}
        >
          {toast.msg}
        </div>
      )}

      {/* Help Dialog */}
      <Dialog open={helpOpen} onOpenChange={setHelpOpen}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>芽米伴学快速指南</DialogTitle>
            <DialogDescription>核心闭环：信任孩子 · 专注番茄钟 · 单元学情追踪</DialogDescription>
          </DialogHeader>
          <div className="flex flex-col gap-3 text-xs leading-relaxed text-muted-foreground">
            <p>
              <strong className="text-foreground">1. 作业无需留证：</strong>
              家长端、钉钉侧与 Mosaico 桌宠确认完成均不再要求拍照留证，充分信任孩子；仅在遇到难题时按左键或语音说「帮我看这道题」按需拍题启发。
            </p>
            <p>
              <strong className="text-foreground">2. Mosaico 番茄钟专注：</strong>
              孩子在桌宠选择作业后可设定 15 / 20 / 25 / 30 分钟番茄钟（或语音说“数学作业定个25分钟番茄钟”），倒计时结束或点击完成即自动打卡并奖励宠粮币。
            </p>
            <p>
              <strong className="text-foreground">3. 单元学情与钉钉同步：</strong>
              作业自动归类到教材对应单元；在钉钉发送单元测验卷照片即可自动记录分数与薄弱点并安排次日巩固。
            </p>
          </div>
        </DialogContent>
      </Dialog>
    </div>
  );
}

export default App;
