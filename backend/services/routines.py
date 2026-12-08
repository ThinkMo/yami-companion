from __future__ import annotations

from datetime import datetime, time as dt_time, timedelta, timezone
import re
from typing import Any, Optional
import uuid

from sqlalchemy import select, update
from sqlalchemy.orm import Session

from backend.models import Reminder, ScheduledRoutine, Student
from backend.reminders.service import dispatch_parent_dingtalk_alert, schedule_or_reschedule_reminder
from backend.services.study_calendar import as_utc, family_zone


def _validate_hhmm(raw: str) -> str:
    m = re.match(r"^\s*(\d{1,2})\s*[:：]\s*(\d{2})\s*$", raw or "")
    if not m:
        raise ValueError("invalid_time_hhmm")
    hh, mm = int(m.group(1)), int(m.group(2))
    if not (0 <= hh <= 23 and 0 <= mm <= 59):
        raise ValueError("invalid_time_hhmm")
    return f"{hh:02d}:{mm:02d}"


def _clean_days(days: Optional[list[int]]) -> list[int]:
    if days is None:
        return [1, 2, 3, 4, 5]
    return sorted({int(d) for d in days if 1 <= int(d) <= 7})


def routine_to_dict(r: ScheduledRoutine) -> dict[str, Any]:
    return {
        "id": r.id,
        "family_id": r.family_id,
        "student_id": r.student_id,
        "title": r.title,
        "spoken_text": r.spoken_text or r.title,
        "time_hhmm": r.time_hhmm,
        "days_of_week": list(r.days_of_week or []),
        "once_date": r.once_date,
        "notify_dingtalk": bool(r.notify_dingtalk),
        "notify_mosaico": bool(r.notify_mosaico),
        "enabled": bool(r.enabled),
        "last_fired_date": r.last_fired_date,
    }


def list_routines(db: Session, family_id: str) -> list[dict[str, Any]]:
    rows = list(
        db.scalars(
            select(ScheduledRoutine)
            .where(ScheduledRoutine.family_id == family_id)
            .order_by(ScheduledRoutine.time_hhmm.asc(), ScheduledRoutine.created_at.asc())
        )
    )
    return [routine_to_dict(r) for r in rows]


def create_routine(
    db: Session,
    *,
    family_id: str,
    title: str,
    time_hhmm: str,
    student_id: Optional[str] = None,
    spoken_text: str = "",
    days_of_week: Optional[list[int]] = None,
    once_date: Optional[str] = None,
    notify_dingtalk: bool = True,
    notify_mosaico: bool = True,
    commit: bool = True,
) -> dict[str, Any]:
    clean_title = (title or "").strip()[:160]
    if len(clean_title) < 2:
        raise ValueError("routine_title_too_short")
    clean_time = _validate_hhmm(time_hhmm)
    if student_id:
        stu = db.get(Student, student_id)
        if stu is None or stu.family_id != family_id:
            raise PermissionError("student_outside_family")
    row = ScheduledRoutine(
        id=f"rtn_{uuid.uuid4().hex[:10]}",
        family_id=family_id,
        student_id=student_id,
        title=clean_title,
        spoken_text=(spoken_text or "").strip()[:300] or f"提醒一下：{clean_title}",
        time_hhmm=clean_time,
        days_of_week=[] if once_date else _clean_days(days_of_week),
        once_date=(once_date or "").strip()[:16] or None,
        notify_dingtalk=bool(notify_dingtalk),
        notify_mosaico=bool(notify_mosaico),
        enabled=True,
    )
    db.add(row)
    if commit:
        db.commit()
    else:
        db.flush()
    return routine_to_dict(row)


def update_routine(
    db: Session,
    *,
    family_id: str,
    routine_id: str,
    patch: dict[str, Any],
) -> dict[str, Any]:
    row = db.get(ScheduledRoutine, routine_id)
    if row is None or row.family_id != family_id:
        raise PermissionError("routine_not_found")
    if "title" in patch and patch["title"] is not None:
        clean_title = str(patch["title"]).strip()[:160]
        if len(clean_title) < 2:
            raise ValueError("routine_title_too_short")
        row.title = clean_title
    if "spoken_text" in patch and patch["spoken_text"] is not None:
        row.spoken_text = str(patch["spoken_text"]).strip()[:300]
    if "time_hhmm" in patch and patch["time_hhmm"] is not None:
        row.time_hhmm = _validate_hhmm(str(patch["time_hhmm"]))
    if "days_of_week" in patch and patch["days_of_week"] is not None:
        row.days_of_week = _clean_days(patch["days_of_week"])
    if "once_date" in patch:
        row.once_date = (str(patch["once_date"]).strip()[:16] or None) if patch["once_date"] else None
    for bfield in ("notify_dingtalk", "notify_mosaico", "enabled"):
        if bfield in patch and patch[bfield] is not None:
            setattr(row, bfield, bool(patch[bfield]))
    if patch.get("enabled") is False or patch.get("notify_mosaico") is False:
        _cancel_device_reminders(db, row)
    db.commit()
    return routine_to_dict(row)


def delete_routine(db: Session, *, family_id: str, routine_id: str) -> bool:
    row = db.get(ScheduledRoutine, routine_id)
    if row is None or row.family_id != family_id:
        raise PermissionError("routine_not_found")
    _cancel_device_reminders(db, row)
    db.delete(row)
    db.commit()
    return True


def _cancel_device_reminders(db: Session, routine: ScheduledRoutine) -> None:
    db.execute(update(Reminder).where(
        Reminder.family_id == routine.family_id,
        Reminder.idempotency_key.startswith(f"routine:{routine.id}:", autoescape=True),
        Reminder.status.in_(("candidate", "snoozed")),
    ).values(status="cancelled"))


def evaluate_due_routines(db: Session, *, now: Optional[datetime] = None) -> dict[str, int]:
    """Check all enabled ScheduledRoutines and dispatch DingTalk + Mosaico alerts at most once/day."""
    now_utc = as_utc(now or datetime.now(timezone.utc))
    rows = list(db.scalars(select(ScheduledRoutine).where(ScheduledRoutine.enabled.is_(True))))
    fired = 0
    dingtalk_sent = 0
    mosaico_queued = 0

    for r in rows:
        tz = family_zone(db, r.family_id)
        local_now = now_utc.astimezone(tz)
        today_iso = local_now.date().isoformat()
        if r.last_fired_date == today_iso:
            continue

        # Check day match
        if r.once_date:
            if r.once_date != today_iso:
                continue
        else:
            days = list(r.days_of_week or [])
            if local_now.isoweekday() not in days:
                continue

        # Check time window: [scheduled, scheduled + 15min]
        try:
            hh, mm = (int(x) for x in r.time_hhmm.split(":"))
        except Exception:
            continue
        target_local = datetime.combine(local_now.date(), dt_time(hh, mm), tzinfo=tz)
        if not (target_local <= local_now <= target_local + timedelta(minutes=15)):
            continue

        # Atomic CAS guard so concurrent workers never double-fire
        claimed = db.execute(
            update(ScheduledRoutine)
            .where(
                ScheduledRoutine.id == r.id,
                (ScheduledRoutine.last_fired_date.is_(None)) | (ScheduledRoutine.last_fired_date != today_iso),
            )
            .values(last_fired_date=today_iso)
        ).rowcount
        if not claimed:
            db.rollback()
            continue
        if r.once_date:
            r.enabled = False
        if r.notify_mosaico:
            target_sid = r.student_id
            if not target_sid:
                students = list(db.scalars(select(Student.id).where(Student.family_id == r.family_id).limit(2)))
                target_sid = students[0] if len(students) == 1 else None
            if target_sid:
                schedule_or_reschedule_reminder(
                    db,
                    idempotency_key=f"routine:{r.id}:{today_iso}",
                    family_id=r.family_id,
                    student_id=target_sid,
                    kind="check",
                    anchor_label=(r.spoken_text or r.title)[:128],
                    scheduled_for=now_utc,
                    commit=False,
                )
                mosaico_queued += 1
        db.commit()
        fired += 1

        # Channel 1: DingTalk family webhook notification
        if r.notify_dingtalk:
            try:
                notification = dispatch_parent_dingtalk_alert(
                    db,
                    family_id=r.family_id,
                    event_key=f"routine:{r.id}:{today_iso}",
                    kind="scheduled_routine",
                    summary=f"定时提醒（{r.time_hhmm}）：{r.title}",
                    now=now_utc,
                )
                dingtalk_sent += int(notification.status == "sent")
            except Exception:
                pass

    # The worker queues reminders; the device records playback separately.
    return {"fired": fired, "dingtalk_sent": dingtalk_sent, "mosaico_sent": 0,
            "mosaico_dispatched": 0, "mosaico_queued": mosaico_queued}
