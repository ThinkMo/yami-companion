"""Family-local dates for assignments, habit plans and growth history."""
from __future__ import annotations

from datetime import date, datetime, time, timedelta, timezone, tzinfo
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError

from sqlalchemy.orm import Session

from backend.models import CustomTask, Family


def family_zone(db: Session, family_id: str, offset_minutes: int | None = None) -> tzinfo:
    family = db.get(Family, family_id)
    try:
        return ZoneInfo((family.timezone if family else None) or "Asia/Shanghai")
    except ZoneInfoNotFoundError:
        return timezone(-timedelta(minutes=max(-840, min(840, offset_minutes if offset_minutes is not None else -480))))


def as_utc(ts: datetime) -> datetime:
    return ts.astimezone(timezone.utc) if ts.tzinfo else ts.replace(tzinfo=timezone.utc)


def local_day(ts: datetime, zone: tzinfo) -> date:
    return as_utc(ts).astimezone(zone).date()


def utc_midnight(day: date, zone: tzinfo) -> datetime:
    return datetime.combine(day, time.min, zone).astimezone(timezone.utc)


def task_status(task: CustomTask, day: date, zone: tzinfo) -> str:
    if task.status != "archived" and task.cadence == "once" and day > local_day(task.created_at, zone):
        return "expired"
    return task.status


def task_scheduled(task: CustomTask, day: date, zone: tzinfo) -> bool:
    first = local_day(task.created_at, zone)
    if task.status != "active" or day < first:
        return False
    if task.cadence == "once":
        return day == first
    return task.cadence != "weekdays" or day.weekday() < 5


def previous_planned_day(day: date, cadence: str) -> date:
    previous = day - timedelta(days=1)
    while cadence == "weekdays" and previous.weekday() >= 5:
        previous -= timedelta(days=1)
    return previous


def current_streak(task: CustomTask, day: date) -> int:
    if not task.last_completed_date:
        return 0
    if task.last_completed_date < previous_planned_day(day, task.cadence).isoformat():
        return 0
    return task.streak_days or 0
