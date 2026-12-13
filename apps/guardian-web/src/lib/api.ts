// Typed API client for Yami Guardian Web

const TOKEN_KEY = "yami_guardian_token";
const FAMILY_KEY = "yami_guardian_family";

export function getStoredToken(): string | null {
  try {
    return localStorage.getItem(TOKEN_KEY);
  } catch {
    return null;
  }
}

export function setStoredAuth(token: string | null, familyId?: string | null) {
  try {
    if (token) localStorage.setItem(TOKEN_KEY, token);
    else localStorage.removeItem(TOKEN_KEY);
    if (familyId !== undefined) {
      if (familyId) localStorage.setItem(FAMILY_KEY, familyId);
      else localStorage.removeItem(FAMILY_KEY);
    }
  } catch {
    // ignore storage errors
  }
}

export function getStoredFamily(): string {
  try {
    return localStorage.getItem(FAMILY_KEY) || "fam_a";
  } catch {
    return "fam_a";
  }
}

export class ApiError extends Error {
  status: number;
  detail: string;
  constructor(status: number, detail: string) {
    super(detail || `HTTP ${status}`);
    this.status = status;
    this.detail = detail;
  }
}

const ERROR_MESSAGES_ZH: Record<string, string> = {
  invalid_credentials: "账号或密码不正确，请检查后重试",
  account_already_exists: "该账号已注册，请直接登录",
  user_not_found: "账号不存在",
  unauthorized: "登录已失效，请重新登录",
  pairing_code_invalid: "配对码无效或已过期",
  pairing_code_expired: "配对码已过期，请在 Mosaico 上查看最新配对码",
};

function extractErrorDetail(data: unknown, status: number): string {
  if (typeof data === "string" && data.trim()) {
    return ERROR_MESSAGES_ZH[data.trim()] || data.trim();
  }
  if (typeof data === "object" && data !== null && "detail" in data) {
    const raw = (data as { detail: unknown }).detail;
    if (typeof raw === "string") {
      return ERROR_MESSAGES_ZH[raw] || raw;
    }
    if (Array.isArray(raw)) {
      const parts = raw
        .map((item) => {
          if (typeof item === "string") return item;
          if (item && typeof item === "object") {
            const obj = item as { loc?: unknown[]; msg?: string };
            const field = Array.isArray(obj.loc) ? obj.loc[obj.loc.length - 1] : "";
            return field ? `${String(field)}: ${obj.msg || "格式有误"}` : obj.msg || "参数校验失败";
          }
          return "";
        })
        .filter(Boolean);
      if (parts.length > 0) return parts.join("；");
    }
    if (raw && typeof raw === "object") {
      try {
        return JSON.stringify(raw);
      } catch {
        return `请求失败 (${status})`;
      }
    }
  }
  return `请求失败 (HTTP ${status})`;
}

export async function apiFetch<T = unknown>(
  path: string,
  options: RequestInit = {}
): Promise<T> {
  const headers = new Headers(options.headers || {});
  const token = getStoredToken();
  if (token) {
    headers.set("Authorization", `Bearer ${token}`);
  } else {
    headers.set("X-Family-Id", getStoredFamily());
  }
  if (options.body && !(options.body instanceof FormData) && !headers.has("Content-Type")) {
    headers.set("Content-Type", "application/json");
  }
  const resp = await fetch(path, { ...options, headers });
  const text = await resp.text();
  let data: unknown = null;
  if (text) {
    try {
      data = JSON.parse(text);
    } catch {
      data = text;
    }
  }
  if (!resp.ok) {
    throw new ApiError(resp.status, extractErrorDetail(data, resp.status));
  }
  return data as T;
}

export interface Student {
  student_id: string;
  id?: string;
  name: string;
  grade: number;
  textbook_version: string;
  subject_textbooks?: Record<string, string>;
  voiceprint_consent: boolean;
  camera_consent: boolean;
}

export function getStudentId(s: Student | null | undefined): string {
  if (!s) return "";
  return s.student_id || s.id || "";
}

export interface AssignmentItem {
  id: string;
  subject: string;
  content: string;
  page_ref?: string | null;
  item_range?: string | null;
  completed: boolean;
  needs_parent_confirm?: boolean;
  unclear_reason?: string | null;
  submission_status?: string;
  due_at?: string | null;
  published_at?: string | null;
  assignment_date?: string | null;
  unit_index?: number | null;
  unit_title?: string | null;
  unit_label?: string | null;
}

export interface CustomTaskItem {
  id: string;
  title: string;
  cadence: string;
  status: string;
  done_today: boolean;
  scheduled_today: boolean;
  streak_days: number;
}

export interface PetSummary {
  breed_cn?: string;
  breed_name?: string;
  pet_name?: string;
  atlas_url?: string;
  stage_url?: string;
  coins?: number;
  hunger?: number;
  happiness?: number;
  habitat_lv?: number;
  habitat_name?: string;
  is_runaway?: boolean;
}

export interface PendingDictationItem {
  session_id: string;
  subject: string;
  title: string;
  status: string;
  word_count: number;
  current_index?: number;
  delivered_at?: string | null;
  received_at?: string | null;
  created_at?: string | null;
}

export interface TodayResponse {
  student_id: string;
  student_name: string;
  today_date: string;
  selected_date: string;
  is_today: boolean;
  assignments: AssignmentItem[];
  needs_action: AssignmentItem[];
  day_notices?: AssignmentItem[];
  pending_dictation?: PendingDictationItem | null;
  timetable?: {
    has_timetable?: boolean;
    today_weekday?: number;
    today_classes?: string[];
    next_school_day_label?: string;
    next_school_day_classes?: string[];
    priority_subjects?: string[];
    prep_hints?: string[];
  };
  stages?: {
    review?: Array<{
      id: string;
      topic_id?: string;
      problem_id?: string;
      method_note?: string;
      status: string;
      due_at?: string;
    }>;
    homework?: AssignmentItem[];
    preview?: AssignmentItem[];
  };
  class_performances?: Array<{
    id: string;
    category?: string;
    title?: string;
    content?: string;
    evidence?: string;
    verified?: boolean;
    created_at?: string;
  }>;
}

export interface SkillItem {
  name: string;
  title_cn: string;
  summary_cn: string;
  description: string;
  is_core?: boolean;
  enabled: boolean;
  lifecycle_status?: string;
  invocation_count?: number;
  last_used_at?: string | null;
}

export interface RoutineItem {
  id: string;
  title: string;
  time_hhmm: string;
  days_of_week: number[];
  notify_dingtalk: boolean;
  notify_mosaico: boolean;
  enabled: boolean;
  student_id?: string | null;
}

export interface CurriculumSubjectProgress {
  subject_key: string;
  subject_cn: string;
  series?: string;
  book_title?: string;
  mastered_units: number;
  in_progress_units: number;
  total_units: number;
  progress_pct: number;
  units: Array<{
    unit_index: number;
    title: string;
    status: string;
    status_cn?: string;
    score?: number | null;
    weak_points?: string[];
    practice_total?: number;
    practice_done?: number;
    evidence?: string[];
  }>;
}

export interface GrowthAnalytics {
  student_id: string;
  daily_completion?: {
    today_homework_done?: number;
    today_homework_total?: number;
    today_homework_pct?: number;
    last_7_days?: Array<{
      date: string;
      homework_done: number;
      homework_total: number;
      homework_pct: number;
    }>;
  };
  monthly_calendar?: {
    month: string;
    first_weekday: number;
    days: Array<{
      date: string;
      day: number;
      homework_total?: number;
      homework_done?: number;
      has_activity?: boolean;
    }>;
  };
  habit_summary?: {
    avg_homework_pct_7d?: number;
    max_streak_days?: number;
    active_task_count?: number;
    done_today_count?: number;
    tasks?: Array<{
      id: string;
      title: string;
      cadence: string;
      status: string;
      streak_days: number;
      scheduled_today: boolean;
      done_today: boolean;
    }>;
  };
  curriculum_progress?: CurriculumSubjectProgress[];
  teacher_praise_board?: {
    total_count: number;
    month_count: number;
    top_subject?: string;
    items: Array<{
      id: string;
      subject?: string;
      teacher_name?: string;
      title: string;
      content: string;
      date?: string;
      source?: string;
    }>;
  };
  emotion_barometer?: {
    highest_risk?: string;
    disclaimer?: string;
    latest_parent_tip?: string;
    recent_signals?: Array<{
      id?: string;
      risk_level?: string;
      label?: string;
      summary?: string;
      created_at?: string;
    }>;
  };
  method_cards?: Array<{
    id: string;
    title: string;
    summary?: string;
    method_note?: string;
    subject?: string;
  }>;
}
