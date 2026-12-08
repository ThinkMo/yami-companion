from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from typing import Literal, Optional
import uuid
import json
import re
import urllib.request
from urllib.parse import parse_qs, urlsplit
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError

from sqlalchemy import or_, select, update
from sqlalchemy.exc import IntegrityError
from sqlalchemy.orm import Session

from backend.models import Assignment, Family, ParentNotification, Reminder
from backend.services.assignments import resolve_submission_status
from backend.services.study_calendar import family_zone

UTC8 = timezone(timedelta(hours=8))


def utcnow() -> datetime:
    return datetime.now(timezone.utc)


def _as_utc(dt: datetime) -> datetime:
    return dt if dt.tzinfo is not None else dt.replace(tzinfo=timezone.utc)


def is_in_quiet_hours(family: Family, now: datetime) -> bool:
    """Check family local quiet hours (default Asia/Shanghai UTC+8, 20:30–07:00)."""
    try:
        zone = ZoneInfo(family.timezone or "Asia/Shanghai")
    except ZoneInfoNotFoundError:
        zone = UTC8
    local = _as_utc(now).astimezone(zone)
    start_minutes = family.quiet_start_hour * 60 + family.quiet_start_minute
    cur_minutes = local.hour * 60 + local.minute
    end_minutes = family.quiet_end_hour * 60 + family.quiet_end_minute
    if start_minutes > end_minutes:
        return cur_minutes >= start_minutes or cur_minutes < end_minutes
    return start_minutes <= cur_minutes < end_minutes


@dataclass(frozen=True)
class DeliveryDecision:
    deliver: bool
    mode: Literal["private_voice", "generic_greeting", "skip"]
    reason: str
    spoken_text: str = ""
    reminder_id: Optional[str] = None


def schedule_or_reschedule_reminder(
    db: Session,
    *,
    idempotency_key: str,
    family_id: str,
    student_id: str,
    kind: Literal["check", "submission", "review", "schedule"],
    anchor_label: str,
    scheduled_for: datetime,
    ttl_minutes: int = 45,
    assignment_id: Optional[str] = None,
    commit: bool = True,
) -> tuple[Reminder, str]:
    """
    Create or reschedule a reminder using the same idempotency_key so snoozes/updates
    never cause double-ringing. Returns (reminder, confirmation_echo).
    """
    asg_ver: Optional[int] = None
    if assignment_id:
        asg = db.get(Assignment, assignment_id)
        if asg is None or asg.family_id != family_id or asg.student_id != student_id:
            raise PermissionError("assignment_outside_student_scope")
        asg_ver = asg.version

    existing = db.scalar(select(Reminder).where(Reminder.idempotency_key == idempotency_key))
    expires_at = scheduled_for + timedelta(minutes=ttl_minutes)
    local_ts = _as_utc(scheduled_for).astimezone(family_zone(db, family_id)).strftime("%H:%M")
    if existing is not None:
        if (existing.family_id, existing.student_id) != (family_id, student_id):
            raise PermissionError("reminder_outside_student_scope")
        existing.scheduled_for = scheduled_for
        existing.expires_at = expires_at
        existing.assignment_version = asg_ver
        existing.anchor_label = anchor_label
        if existing.status in ("candidate", "snoozed"):
            existing.status = "snoozed"
        if commit:
            db.commit()
            db.refresh(existing)
        else:
            db.flush()
        return existing, f"改到 {local_ts} 提醒你{anchor_label}，对吗？"

    rem = Reminder(
        id=f"rem_{uuid.uuid4().hex[:12]}",
        idempotency_key=idempotency_key,
        family_id=family_id,
        student_id=student_id,
        assignment_id=assignment_id,
        assignment_version=asg_ver,
        kind=kind,
        anchor_label=anchor_label,
        scheduled_for=scheduled_for,
        expires_at=expires_at,
        status="candidate",
    )
    db.add(rem)
    if commit:
        db.commit()
        db.refresh(rem)
    else:
        db.flush()
    return rem, f"好，{local_ts} 提醒你{anchor_label}，对吗？"


def evaluate_reminder_delivery(
    db: Session,
    *,
    reminder_id: str,
    current_student_id: Optional[str],
    device_quiet_mode: bool = False,
    is_interacting: bool = False,
    now: Optional[datetime] = None,
) -> DeliveryDecision:
    """
    Dual-gate delivery check (Architecture §8):
    - Server checks: expiry, quiet hours, assignment revision staleness, task/submission already done.
    - Device checks: quiet mode, active interaction, and student identity match.
      Never plays private task info to the wrong or unconfirmed student.
    """
    now = now or utcnow()
    rem = db.get(Reminder, reminder_id)
    if rem is None:
        return DeliveryDecision(False, "skip", "not_found")
    if rem.status in ("delivered", "cancelled", "expired"):
        return DeliveryDecision(False, "skip", f"already_{rem.status}", reminder_id=rem.id)
    if _as_utc(rem.expires_at) <= now:
        rem.status = "expired"
        db.commit()
        return DeliveryDecision(False, "skip", "expired_no_catchup", reminder_id=rem.id)
    if _as_utc(rem.scheduled_for) > now:
        return DeliveryDecision(False, "skip", "not_due_yet", reminder_id=rem.id)

    family = db.get(Family, rem.family_id)
    if family and is_in_quiet_hours(family, now):
        return DeliveryDecision(False, "skip", "family_quiet_hours", reminder_id=rem.id)

    # Check assignment revision & completion/submission state
    if rem.assignment_id:
        asg = db.get(Assignment, rem.assignment_id)
        if asg is None:
            rem.status = "cancelled"
            db.commit()
            return DeliveryDecision(False, "skip", "assignment_removed", reminder_id=rem.id)
        if rem.assignment_version is not None and asg.version != rem.assignment_version:
            rem.status = "cancelled"
            db.commit()
            return DeliveryDecision(False, "skip", "assignment_revised_stale", reminder_id=rem.id)
        if rem.kind == "check" and asg.completed:
            rem.status = "cancelled"
            db.commit()
            return DeliveryDecision(False, "skip", "assignment_already_completed", reminder_id=rem.id)
        if rem.kind == "submission" and resolve_submission_status(asg) in ("parent_confirmed", "photo", "child_said_done"):
            rem.status = "cancelled"
            db.commit()
            return DeliveryDecision(False, "skip", "submission_already_confirmed", reminder_id=rem.id)

    if device_quiet_mode or is_interacting:
        return DeliveryDecision(False, "skip", "device_busy_or_quiet", reminder_id=rem.id)

    if current_student_id != rem.student_id:
        return DeliveryDecision(
            True,
            "generic_greeting",
            "student_unconfirmed_or_mismatch",
            spoken_text="准备好了就叫我。",
            reminder_id=rem.id,
        )

    return DeliveryDecision(
        True,
        "private_voice",
        "deliver_private",
        spoken_text=f"约好啦，我们来看看：{rem.anchor_label}。",
        reminder_id=rem.id,
    )


def ack_reminder_delivered(
    db: Session,
    *,
    reminder_id: str,
    now: Optional[datetime] = None,
) -> Reminder:
    """Idempotent delivery acknowledgement from Mosaico."""
    now = now or utcnow()
    rem = db.get(Reminder, reminder_id)
    if rem is None:
        raise ValueError("reminder_not_found")
    if rem.status != "delivered":
        rem.status = "delivered"
        rem.delivered_at = now
        db.commit()
        db.refresh(rem)
    return rem


def claim_device_reminder(
    db: Session, *, family_id: str, student_id: str, device_id: str, now: datetime,
) -> Optional[DeliveryDecision]:
    claimable = (
        Reminder.family_id == family_id,
        Reminder.student_id == student_id,
        Reminder.status.in_(("candidate", "snoozed")),
        Reminder.scheduled_for <= now,
        Reminder.expires_at > now,
        or_(Reminder.delivery_device_id.is_(None), Reminder.delivery_device_id == device_id),
    )
    reminder_ids = list(db.scalars(
        select(Reminder.id).where(*claimable).order_by(Reminder.scheduled_for, Reminder.id)
    ))
    for reminder_id in reminder_ids:
        decision = evaluate_reminder_delivery(db, reminder_id=reminder_id, current_student_id=student_id, now=now)
        if not decision.deliver:
            continue
        result = db.execute(update(Reminder).where(Reminder.id == reminder_id, *claimable)
                            .values(delivery_device_id=device_id).execution_options(synchronize_session="fetch"))
        db.commit()
        if result.rowcount:
            return decision
    return None


def confirm_device_reminder_played(
    db: Session, *, family_id: str, device_id: str, reminder_id: str, now: datetime,
) -> bool:
    ownership = (Reminder.id == reminder_id, Reminder.family_id == family_id,
                 Reminder.delivery_device_id == device_id)
    result = db.execute(update(Reminder).where(*ownership, Reminder.status.in_(("candidate", "snoozed")))
                        .values(status="delivered", delivered_at=now))
    db.commit()
    return bool(result.rowcount) or db.scalar(select(Reminder.id).where(
        *ownership, Reminder.status == "delivered"
    )) is not None


def dispatch_parent_dingtalk_alert(
    db: Session,
    *,
    family_id: str,
    event_key: str,
    kind: Literal["needs_parent_submit", "unclear_assignment", "auth_expired"],
    summary: str,
    now: Optional[datetime] = None,
) -> ParentNotification:
    """
    Plan A: Family-owned DingTalk Webhook bot alert (completely isolated from school class group).
    Idempotent by event_key; defers during family quiet hours.
    """
    now = now or utcnow()
    existing = db.scalar(select(ParentNotification).where(ParentNotification.event_key == event_key))
    if existing is not None:
        return existing

    family = db.get(Family, family_id)
    if family is None:
        raise ValueError("family_not_found")
    notif = ParentNotification(
        id=f"pnot_{uuid.uuid4().hex[:12]}",
        event_key=event_key,
        family_id=family_id,
        kind=kind,
        summary=summary,
        status="pending",
        created_at=now,
    )
    db.add(notif)
    try:
        db.commit()
    except IntegrityError:
        db.rollback()
        existing = db.scalar(select(ParentNotification).where(ParentNotification.event_key == event_key))
        if existing is None:
            raise
        return existing
    _deliver_notification(db, notif, family, now)
    return notif


def _valid_webhook(url: str) -> bool:
    try:
        parsed = urlsplit(url)
        tokens = parse_qs(parsed.query).get("access_token", [])
        return (parsed.scheme == "https" and parsed.netloc == "oapi.dingtalk.com"
                and parsed.path == "/robot/send" and len(tokens) == 1
                and re.fullmatch(r"[0-9a-fA-F]{64}", tokens[0]) is not None)
    except ValueError:
        return False


def _deliver_notification(db: Session, row: ParentNotification, family: Family, now: datetime):
    url = (family.dingtalk_webhook_url or "").strip()
    if not url:
        row.status = "no_webhook"
    elif not _valid_webhook(url):
        row.status = "invalid_webhook"
    elif is_in_quiet_hours(family, now):
        row.status = "deferred_quiet"
    else:
        claimed = db.execute(update(ParentNotification).where(
            ParentNotification.id == row.id,
            ParentNotification.status.in_(("pending", "deferred_quiet")),
        ).values(status="sending")).rowcount
        db.commit()
        if not claimed:
            db.refresh(row)
            return
        body = {"msgtype": "markdown", "markdown": {"title": "芽米家庭提醒", "text": row.summary}}
        req = urllib.request.Request(url, data=json.dumps(body).encode(), headers={"Content-Type":"application/json"})
        try:
            with urllib.request.urlopen(req, timeout=8) as response:
                receipt = json.load(response)
            row.status = "sent" if str(receipt.get("errcode")) == "0" else "failed:dingtalk_receipt"
        except Exception as exc:
            row.status = f"failed:{type(exc).__name__}"[:32]
    db.commit()


def deliver_deferred_notifications(db: Session, *, now: datetime) -> int:
    rows = db.scalars(select(ParentNotification).where(
        ParentNotification.status.in_(("pending", "deferred_quiet")))).all()
    delivered = 0
    for row in rows:
        family = db.get(Family, row.family_id)
        if family and not is_in_quiet_hours(family, now):
            _deliver_notification(db, row, family, now)
            delivered += int(row.status == "sent")
    return delivered
