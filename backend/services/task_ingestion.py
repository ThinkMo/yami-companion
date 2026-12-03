from __future__ import annotations

from datetime import datetime, time as dt_time, timedelta, timezone
from difflib import SequenceMatcher
import re
from typing import Optional
import uuid

from sqlalchemy import select
from sqlalchemy.orm import Session

from backend.models import Assignment, AssignmentRevision, Reminder
from backend.services.study_calendar import as_utc, family_zone, local_day


def normalize_task_text(text: str) -> str:
    """Normalize Chinese/ASCII homework phrasing for cross-channel dedup (e.g. 第42页 == P42)."""
    s = (text or "").strip().lower()
    # Unify Chinese page expressions: "第 42 页" / "42页" / "p.42" / "P 42" -> "p42"
    s = re.sub(r"第\s*(\d+)\s*页", r"p\1", s)
    s = re.sub(r"(\d+)\s*页", r"p\1", s)
    s = re.sub(r"\bp[\.\s]*(\d+)", r"p\1", s)
    # Strip punctuation and whitespace
    s = re.sub(r"[\s,，。．.、;；:：!！?？\-–—~～\(\)（）\[\]【】《》\"'“”‘’]+", "", s)
    return s


def compute_local_due_at(
    db: Session,
    family_id: str,
    *,
    published_at: datetime,
    submission_mode: str = "paper_next_day",
    content: str = "",
) -> datetime:
    """Compute sensible due_at in the family's local timezone (never in the past)."""
    tz = family_zone(db, family_id)
    pub_utc = as_utc(published_at)
    pub_local = pub_utc.astimezone(tz)
    pub_date = pub_local.date()

    is_tonight = (
        any(k in (content or "") for k in ("今晚", "今天", "当晚"))
        or submission_mode in ("dingtalk_online", "photo_upload")
    )
    if is_tonight:
        target_local = datetime.combine(pub_date, dt_time(21, 30), tzinfo=tz)
        if target_local <= pub_local:
            target_local = pub_local + timedelta(hours=2)
    else:
        target_local = datetime.combine(pub_date + timedelta(days=1), dt_time(8, 0), tzinfo=tz)
    return target_local.astimezone(timezone.utc)


def find_same_day_duplicate(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    subject: str,
    content: str,
    published_at: datetime,
    page_ref: Optional[str] = None,
    candidates: Optional[list[Assignment]] = None,
) -> Optional[Assignment]:
    """Find a semantically duplicate assignment strictly within the SAME local study_day."""
    tz = family_zone(db, family_id)
    target_day = local_day(published_at, tz)
    norm_new = normalize_task_text(f"{page_ref or ''} {content}")
    if not norm_new:
        return None

    rows = candidates
    if rows is None:
        rows = list(
            db.scalars(
                select(Assignment).where(
                    Assignment.family_id == family_id,
                    Assignment.student_id == student_id,
                    Assignment.subject == subject,
                )
            )
        )

    for row in rows:
        if row.subject != subject:
            continue
        if local_day(row.published_at, tz) != target_day:
            continue
        norm_old = normalize_task_text(f"{row.page_ref or ''} {row.content}")
        if not norm_old:
            continue
        if norm_new == norm_old:
            return row
        if len(norm_new) >= 4 and len(norm_old) >= 4:
            if norm_new in norm_old or norm_old in norm_new:
                return row
        if SequenceMatcher(None, norm_new, norm_old).ratio() >= 0.78:
            return row
    return None


def revise_same_day_assignment(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    subject: str,
    new_content: str,
    published_at: datetime,
    source_message_id: str,
    page_ref: Optional[str] = None,
    submission_mode: Optional[str] = None,
    commit: bool = False,
) -> Optional[Assignment]:
    """Apply a teacher correction to an existing same-day assignment of the same subject."""
    tz = family_zone(db, family_id)
    target_day = local_day(published_at, tz)
    rows = list(
        db.scalars(
            select(Assignment)
            .where(
                Assignment.family_id == family_id,
                Assignment.student_id == student_id,
                Assignment.subject == subject,
            )
            .order_by(Assignment.published_at.desc())
        )
    )
    target = next((r for r in rows if local_day(r.published_at, tz) == target_day), None)
    if target is None:
        return None

    target.version = int(target.version or 1) + 1
    target.content = new_content.strip()
    if page_ref is not None:
        target.page_ref = page_ref
    if submission_mode and submission_mode in ("paper_next_day", "dingtalk_online", "photo_upload", "none", "unknown"):
        target.submission_mode = submission_mode
    db.add(
        AssignmentRevision(
            assignment_id=target.id,
            version=target.version,
            source_message_id=source_message_id[:128],
            content=target.content,
            page_ref=target.page_ref,
            item_range=target.item_range,
            published_at=as_utc(published_at),
        )
    )
    stale_rems = list(
        db.scalars(
            select(Reminder).where(
                Reminder.assignment_id == target.id,
                Reminder.status.in_(("candidate", "snoozed")),
            )
        )
    )
    for r in stale_rems:
        r.status = "cancelled"

    if commit:
        db.commit()
    else:
        db.flush()
    return target


def upsert_learning_task(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    subject: str,
    content: str,
    source_conversation_id: str,
    sender_id: str,
    sender_name: str = "",
    page_ref: Optional[str] = None,
    submission_mode: str = "paper_next_day",
    published_at: Optional[datetime] = None,
    needs_parent_confirm: bool = False,
    unclear_reason: Optional[str] = None,
    commit: bool = True,
) -> tuple[Assignment, bool]:
    """Unified cross-channel learning task creator with same-study-day semantic deduplication.

    Returns (assignment, created: bool). When `created` is False, an equivalent same-day
    assignment already existed and is returned without duplicating it.
    """
    now = as_utc(published_at or datetime.now(timezone.utc))
    clean_subj = (subject or "数学").strip()[:16]
    clean_content = (content or "").strip()
    clean_pref = (page_ref or "").strip()[:32] or None

    dup = find_same_day_duplicate(
        db,
        family_id=family_id,
        student_id=student_id,
        subject=clean_subj,
        content=clean_content,
        published_at=now,
        page_ref=clean_pref,
    )
    if dup is not None:
        return dup, False

    smode = submission_mode if submission_mode in ("paper_next_day", "dingtalk_online", "photo_upload", "none", "unknown") else "paper_next_day"
    due_at = compute_local_due_at(db, family_id, published_at=now, submission_mode=smode, content=clean_content)
    asg_id = f"asg_{uuid.uuid4().hex[:12]}"
    msg_id = f"tsk_{asg_id}"
    asg = Assignment(
        id=asg_id,
        family_id=family_id,
        student_id=student_id,
        source_conversation_id=source_conversation_id[:128],
        source_message_id=msg_id,
        sender_id=sender_id[:128],
        sender_name=(sender_name or "")[:64],
        subject=clean_subj,
        content=clean_content,
        page_ref=clean_pref,
        submission_mode=smode,
        due_at=due_at,
        published_at=now,
        version=1,
        needs_parent_confirm=needs_parent_confirm,
        unclear_reason=unclear_reason,
        expires_at=due_at + timedelta(days=7),
    )
    db.add(asg)
    db.flush()
    db.add(
        AssignmentRevision(
            assignment_id=asg.id,
            version=1,
            source_message_id=msg_id,
            content=asg.content,
            page_ref=asg.page_ref,
            item_range=asg.item_range,
            published_at=now,
        )
    )
    from backend.services.unit_mastery import track_unit_progress_from_task

    track_unit_progress_from_task(
        db,
        family_id=family_id,
        student_id=student_id,
        subject=clean_subj,
        content=clean_content,
        page_ref=clean_pref,
        commit=False,
    )
    if commit:
        db.commit()
    else:
        db.flush()
    return asg, True
