from __future__ import annotations

from datetime import date, datetime, timedelta, timezone
from typing import Any, Optional

from sqlalchemy.orm import Session

from backend.models import Student, StudentTimetable
from backend.services.study_calendar import family_zone, local_day

WEEKDAY_LABELS = {
    1: "周一",
    2: "周二",
    3: "周三",
    4: "周四",
    5: "周五",
    6: "周六",
    7: "周日",
}

SPECIAL_GEAR_HINTS = {
    "体育": "穿运动鞋/运动服",
    "美术": "带画笔和美术袋",
    "音乐": "带音乐书/乐器",
    "科学": "检查是否需带实验材料",
    "信息": "带信息课本",
    "劳动": "检查劳动实践工具",
}


def normalize_schedule(raw: dict[str, Any]) -> dict[str, list[str]]:
    out: dict[str, list[str]] = {}
    for k, v in (raw or {}).items():
        day_str = str(k).strip()
        if day_str not in {"1", "2", "3", "4", "5", "6", "7"}:
            continue
        if isinstance(v, str):
            items = [s.strip() for s in v.replace("，", ",").replace("、", ",").split(",") if s.strip()]
        elif isinstance(v, list):
            items = [str(s).strip() for s in v if str(s).strip()]
        else:
            items = []
        out[day_str] = items[:12]
    return out


def get_timetable(db: Session, family_id: str, student_id: str) -> dict[str, Any]:
    stu = db.get(Student, student_id)
    if stu is None or stu.family_id != family_id:
        raise PermissionError("student_outside_family")
    row = db.get(StudentTimetable, student_id)
    return {
        "student_id": student_id,
        "schedule": normalize_schedule(row.schedule if row else {}),
        "updated_at": row.updated_at.isoformat() if row and row.updated_at else None,
    }


def save_timetable(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    schedule: dict[str, Any],
    commit: bool = True,
) -> dict[str, Any]:
    stu = db.get(Student, student_id)
    if stu is None or stu.family_id != family_id:
        raise PermissionError("student_outside_family")
    clean = normalize_schedule(schedule)
    row = db.get(StudentTimetable, student_id)
    if row is None:
        row = StudentTimetable(student_id=student_id, family_id=family_id, schedule=clean)
        db.add(row)
    else:
        row.schedule = clean
    if commit:
        db.commit()
    else:
        db.flush()
    return {
        "student_id": student_id,
        "schedule": clean,
        "updated_at": row.updated_at.isoformat() if row.updated_at else None,
    }


def build_today_timetable_context(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    assignments: list[dict[str, Any]],
    view_date: Optional[date] = None,
) -> dict[str, Any]:
    """Combine weekly timetable with today's homework to generate actionable evening prep hints."""
    tz = family_zone(db, family_id)
    day = view_date or local_day(datetime.now(timezone.utc), tz)
    tomorrow = day + timedelta(days=1)
    # If Friday evening, next school day is Monday
    next_school_day = tomorrow + timedelta(days=2) if day.isoweekday() == 5 else (
        tomorrow + timedelta(days=1) if day.isoweekday() == 6 else tomorrow
    )

    row = db.get(StudentTimetable, student_id)
    sched = normalize_schedule(row.schedule if row else {})
    today_wd = day.isoweekday()
    next_wd = next_school_day.isoweekday()

    today_classes = sched.get(str(today_wd), [])
    next_classes = sched.get(str(next_wd), [])

    hw_subjects = {
        str(a.get("subject") or "")
        for a in assignments
        if not a.get("completed") and a.get("subject") not in ("家校通知", "")
    }
    priority_subjects = [s for s in dict.fromkeys(next_classes) if s in hw_subjects]

    hints: list[str] = []
    next_label = "明天" if next_school_day == tomorrow else WEEKDAY_LABELS[next_wd]
    if priority_subjects:
        hints.append(f"{next_label}有{'、'.join(priority_subjects)}课，今晚建议优先完成并装入书包。")
    gear_notes = [f"{s}（{SPECIAL_GEAR_HINTS[s]}）" for s in dict.fromkeys(next_classes) if s in SPECIAL_GEAR_HINTS]
    if gear_notes:
        hints.append(f"{next_label}特色课准备：{'；'.join(gear_notes)}。")

    return {
        "has_timetable": bool(sched),
        "today_weekday": WEEKDAY_LABELS[today_wd],
        "today_classes": today_classes,
        "next_school_day_label": next_label,
        "next_school_day_classes": next_classes,
        "priority_subjects": priority_subjects,
        "prep_hints": hints,
    }
