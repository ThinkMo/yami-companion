import { lazy, Suspense, useCallback, useEffect, useLayoutEffect, useMemo, useRef, useState } from "react";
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
  getStoredFamily,
  getStoredToken,
  getStudentId,
  setStoredAuth,
  type CustomTaskItem,
  type GrowthAnalytics,
  type PetSummary,
  type SkillItem,
  type Student,
  type TodayResponse,
} from "@/lib/api";
import { useDwsSync } from "@/lib/useDwsSync";
import { useGuardianData } from "@/lib/useGuardianData";
import { cn } from "@/lib/utils";

type NavTab = "today" | "growth" | "skills" | "settings";
const VALID_TABS: NavTab[] = ["today", "growth", "skills", "settings"];
const VALID_SETTINGS_TABS = ["profile", "schedule", "devices", "pet", "backend"] as const;
type SettingsSubTab = (typeof VALID_SETTINGS_TABS)[number];

const STUDENT_STORAGE_KEY = "yami_guardian_selected_student";
const SettingsView = lazy(async () => {
  const { SettingsView } = await import("@/components/SettingsView");
  return { default: SettingsView };
});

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

interface GuardianAccount {
  familyId: string;
  accountName: string;
  initialStudents: Student[];
}

export function App() {
  const [account, setAccount] = useState<GuardianAccount | null>(null);
  const [booting, setBooting] = useState(true);
  const [bootError, setBootError] = useState("");
  const bootRequest = useRef<AbortController | null>(null);

  const bootstrap = useCallback(async () => {
    bootRequest.current?.abort();
    const request = new AbortController();
    const { signal } = request;
    bootRequest.current = request;
    setBooting(true);
    setBootError("");
    try {
      let familyId: string;
      let accountName = "家长";
      const token = getStoredToken();
      if (token) {
        const me = await apiFetch<{
          user: { account: string; display_name: string };
          family: { id: string };
        }>("/v1/auth/me", { signal });
        if (signal.aborted) return;
        familyId = me.family.id;
        accountName = me.user.display_name || me.user.account || accountName;
        setStoredAuth(token, familyId);
      } else {
        // Anonymous access uses the server's demo family, never a previous login.
        setStoredAuth(null, null);
        familyId = getStoredFamily();
      }
      const initialStudents = await apiFetch<Student[]>("/v1/guardian/students", { signal });
      if (!signal.aborted) setAccount({ familyId, accountName, initialStudents });
    } catch (error) {
      if (signal.aborted) return;
      setAccount(null);
      if (error instanceof ApiError && [401, 403].includes(error.status)) {
        setStoredAuth(null, null);
      } else {
        setBootError(error instanceof Error ? error.message : "加载家长端失败");
      }
    } finally {
      if (!signal.aborted) setBooting(false);
    }
  }, []);

  useEffect(() => {
    void bootstrap();
    return () => bootRequest.current?.abort();
  }, [bootstrap]);

  function handleLogout() {
    const logout = apiFetch("/v1/auth/logout", { method: "POST" });
    bootRequest.current?.abort();
    setStoredAuth(null, null);
    setAccount(null);
    void logout.catch(() => {});
  }

  if (booting || bootError) {
    return (
      <div className="min-h-screen flex flex-col gap-3 items-center justify-center bg-background text-sm text-muted-foreground">
        {booting ? "正在加载芽米家长端..." : (
          <>
            <p>{bootError}</p>
            <Button variant="outline" onClick={bootstrap}>重试</Button>
          </>
        )}
      </div>
    );
  }

  if (!account) return <AuthScreen onSuccess={bootstrap} />;

  return <GuardianSession key={account.familyId} account={account} onLogout={handleLogout} />;
}

function GuardianSession({ account, onLogout }: { account: GuardianAccount; onLogout: () => void }) {
  const { familyId, accountName, initialStudents } = account;
  const dwsSync = useDwsSync(familyId);
  const initialRoute = parseHashRoute();
  const [tab, setTabState] = useState<NavTab>(initialRoute.tab);
  const [settingsSubTab, setSettingsSubTabState] = useState<SettingsSubTab>(initialRoute.settingsSub);
  const [students, setStudents] = useState(initialStudents);
  const studentStorageKey = `${STUDENT_STORAGE_KEY}:${familyId}`;
  const [studentId, setStudentId] = useState<string>(() => {
    try {
      return localStorage.getItem(studentStorageKey) || "";
    } catch {
      return "";
    }
  });
  const currentStudent = students.find((s) => getStudentId(s) === studentId) || students[0] || null;
  const activeStudentId = getStudentId(currentStudent);
  const [dateSelection, setDateSelection] = useState({ studentId: activeStudentId, date: "" });
  const selectedDate = dateSelection.studentId === activeStudentId ? dateSelection.date : "";

  const setSelectedDate = useCallback((date: string) => {
    setDateSelection({ studentId: activeStudentId, date });
  }, [activeStudentId]);

  useEffect(() => {
    try {
      if (activeStudentId) localStorage.setItem(studentStorageKey, activeStudentId);
      else localStorage.removeItem(studentStorageKey);
    } catch {
      // The current selection still works when storage is unavailable.
    }
  }, [activeStudentId, studentStorageKey]);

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

  const studentsRequest = useRef<AbortController | null>(null);
  useLayoutEffect(() => {
    studentsRequest.current = new AbortController();
    return () => studentsRequest.current?.abort();
  }, []);
  const loadStudents = useCallback(async () => {
    const previous = studentsRequest.current;
    if (!previous || previous.signal.aborted) return;
    previous.abort();
    const request = new AbortController();
    studentsRequest.current = request;
    try {
      const list = await apiFetch<Student[]>("/v1/guardian/students", { signal: request.signal });
      if (!request.signal.aborted) setStudents(list);
    } catch (error) {
      if (!request.signal.aborted) throw error;
    }
  }, []);

  const [helpOpen, setHelpOpen] = useState(false);
  const toastScope = useMemo(() => ({}), [tab, activeStudentId, selectedDate]);
  const activeToastScope = useRef<typeof toastScope | null>(null);
  const [toast, setToast] = useState<{ msg: string; tone: "ok" | "err"; scope: typeof toastScope } | null>(null);
  useLayoutEffect(() => {
    activeToastScope.current = toastScope;
    return () => { activeToastScope.current = null; };
  }, [toastScope]);

  const showToast = useCallback((msg: string, tone: "ok" | "err" = "ok") => {
    if (activeToastScope.current !== toastScope) return;
    const next = { msg, tone, scope: toastScope };
    setToast(next);
    window.setTimeout(() => {
      setToast((prev) => (prev === next ? null : prev));
    }, 3000);
  }, [toastScope]);

  const loadToday = useCallback(async (signal: AbortSignal) => {
    const qs = selectedDate ? `?target_date=${encodeURIComponent(selectedDate)}` : "";
    const [today, customTasks, petResponse] = await Promise.all([
      apiFetch<TodayResponse>(`/v1/guardian/students/${activeStudentId}/today${qs}`, { signal }),
      apiFetch<CustomTaskItem[]>(`/v1/guardian/students/${activeStudentId}/custom-tasks`, { signal }).catch(() => []),
      apiFetch<{ pet?: PetSummary } | PetSummary>(
        `/v1/guardian/students/${activeStudentId}/pet`, { signal }
      ).catch(() => null),
    ]);
    const pet = petResponse && "pet" in petResponse && petResponse.pet
      ? petResponse.pet
      : petResponse as PetSummary | null;
    return { today, customTasks: Array.isArray(customTasks) ? customTasks : [], pet };
  }, [activeStudentId, selectedDate]);

  const loadGrowth = useCallback((signal: AbortSignal) => (
    apiFetch<GrowthAnalytics>(`/v1/guardian/students/${activeStudentId}/growth/analytics`, { signal })
  ), [activeStudentId]);

  const loadSkills = useCallback(async (signal: AbortSignal) => {
    const res = await apiFetch<{ skills?: SkillItem[] } | SkillItem[]>(
      `/v1/guardian/students/${activeStudentId}/skills`, { signal }
    );
    return Array.isArray(res) ? res : res.skills || [];
  }, [activeStudentId]);

  const onTodayError = useCallback((error: unknown) => {
    showToast(error instanceof Error ? error.message : "加载今日数据失败", "err");
  }, [showToast]);
  const onGrowthError = useCallback((error: unknown) => {
    showToast(error instanceof Error ? error.message : "加载成长数据失败", "err");
  }, [showToast]);
  const onSkillsError = useCallback((error: unknown) => {
    showToast(error instanceof Error ? error.message : "加载技能列表失败", "err");
  }, [showToast]);
  const today = useGuardianData(tab === "today" && activeStudentId ? loadToday : null, onTodayError);
  const growth = useGuardianData(tab === "growth" && activeStudentId ? loadGrowth : null, onGrowthError);
  const skills = useGuardianData(tab === "skills" && activeStudentId ? loadSkills : null, onSkillsError);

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
              value={activeStudentId}
              onValueChange={(val) => {
                setStudentId(val);
                setDateSelection({ studentId: val, date: "" });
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

          <Button variant="ghost" size="icon" className="size-8" onClick={onLogout} title="退出登录">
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
          {tab === "settings" ? (
            <Suspense fallback={<p className="text-sm text-muted-foreground">正在加载设置...</p>}>
              <SettingsView
                key={activeStudentId}
                student={currentStudent}
                students={students}
                dwsSync={dwsSync}
                activeSubTab={settingsSubTab}
                onSubTabChange={(sub) => setSettingsSubTab(sub as SettingsSubTab)}
                onRefreshStudents={loadStudents}
                onToast={showToast}
              />
            </Suspense>
          ) : !currentStudent ? (
            <div className="rounded-xl border border-dashed border-border p-12 text-center text-sm text-muted-foreground">
              暂无学生档案，请前往「设置」添加孩子。
            </div>
          ) : tab === "today" ? (
            <TodayView
              key={JSON.stringify([activeStudentId, selectedDate])}
              studentId={activeStudentId}
              today={today.data?.today ?? null}
              customTasks={today.data?.customTasks ?? []}
              pet={today.data?.pet ?? null}
              selectedDate={selectedDate}
              loading={today.loading}
              onSelectDate={setSelectedDate}
              onRefresh={today.refresh}
              onToast={showToast}
            />
          ) : tab === "growth" ? (
            <GrowthView
              key={activeStudentId}
              studentId={activeStudentId}
              studentName={currentStudent.name}
              analytics={growth.data}
              loading={growth.loading}
              onRefresh={growth.refresh}
              onToast={showToast}
            />
          ) : (
            <SkillsView
              key={activeStudentId}
              studentId={activeStudentId}
              studentName={currentStudent.name}
              skills={skills.data ?? []}
              loading={skills.loading}
              onRefresh={skills.refresh}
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
      {toast?.scope === toastScope && (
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
