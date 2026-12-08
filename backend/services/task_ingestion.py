from __future__ import annotations

from datetime import datetime, time as dt_time, timedelta, timezone
import re
from typing import Optional
import unicodedata
import uuid

from sqlalchemy import select, update
from sqlalchemy.orm import Session

from backend.models import Assignment, AssignmentRevision, Reminder, Student
from backend.services.assignments import assignment_day_and_body, resolve_assignment_local_date
from backend.services.study_calendar import as_utc, family_zone, local_day


_PAGE = re.compile(r"第?\s*(\d+(?:-\d+)?)\s*页|(?<![a-z0-9])p\.?\s*(\d+(?:-\d+)?)(?![a-z0-9])")


def _normalize_characters(text: str) -> str:
    text = unicodedata.normalize("NFKC", text or "").strip().lower()
    return re.sub(r"\s*[-–—−]\s*", "-", text)


def normalize_task_text(text: str) -> str:
    """Normalize formatting while keeping the separators that distinguish exercises."""
    text = _normalize_characters(text)
    text = re.sub(r"第\s*(?=\d+-\d+\s*题)", "", text)
    text = re.sub(r"\s+", " ", text)
    text = re.sub(r"(?<![a-z0-9]) | (?![a-z0-9])", "", text)
    return text.rstrip("。.!！")


def _task_identity(
    content: str, subject: str, page_ref: Optional[str], item_range: Optional[str],
) -> tuple[tuple[str, str, str], Optional[str]]:
    body = _normalize_characters(content)
    body = re.sub(rf"^{re.escape(subject.lower())}\s*:\s*", "", body)
    page = normalize_task_text(page_ref or "")
    page_label = _PAGE.fullmatch(page)
    if page_label:
        page = f"p{page_label.group(1) or page_label.group(2)}"

    page_position = None
    pages = list(_PAGE.finditer(body))
    if len(pages) == 1:
        match = pages[0]
        embedded_page = f"p{match.group(1) or match.group(2)}"
        if not page or page == embedded_page:
            page = embedded_page
            page_position = normalize_task_text(body[:match.start()])
            body = body[:match.start()] + " " + body[match.end():]

    body = normalize_task_text(body)
    items = normalize_task_text(item_range or "")
    if items and re.search(rf"(?<![a-z0-9]){re.escape(items)}(?![a-z0-9])", body):
        items = ""
    return (body, page, items), page_position


def lock_student_assignment_writes(db: Session, family_id: str, student_id: str) -> None:
    """Serialize assignment lookup and write through the caller's transaction."""
    filters = (Student.id == student_id, Student.family_id == family_id)
    if db.get_bind().dialect.name == "sqlite":
        # SQLite has no row locks. Acquire its write lock before looking up assignments.
        db.execute(update(Student).where(*filters).values(name=Student.name).execution_options(synchronize_session=False))
    else:
        db.execute(select(Student.id).where(*filters).with_for_update())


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
    item_range: Optional[str] = None,
    candidates: Optional[list[Assignment]] = None,
) -> Optional[Assignment]:
    """Find a semantically duplicate assignment strictly within the SAME local study_day."""
    tz = family_zone(db, family_id)
    target_day, body = assignment_day_and_body(content, local_day(published_at, tz))
    identity, page_position = _task_identity(body, subject, page_ref, item_range)
    if not any(identity):
        return None

    rows = candidates
    if rows is None:
        rows = list(
            db.scalars(
                select(Assignment).where(
                    Assignment.family_id == family_id,
                    Assignment.student_id == student_id,
                    Assignment.subject == subject,
                ).order_by(Assignment.published_at, Assignment.id)
            )
        )

    for row in rows:
        if (row.family_id, row.student_id, row.subject) != (family_id, student_id, subject):
            continue
        study_day, row_body = assignment_day_and_body(row.content, local_day(row.published_at, tz))
        if study_day != target_day:
            continue
        row_identity, row_position = _task_identity(row_body, row.subject, row.page_ref, row.item_range)
        if row_identity != identity:
            continue
        if page_position is None or row_position is None or page_position == row_position:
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
    lock_student_assignment_writes(db, family_id, student_id)
    tz = family_zone(db, family_id)
    target_day = resolve_assignment_local_date(published_at, new_content, zone=tz)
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
    target = next(
        (r for r in rows if resolve_assignment_local_date(r.published_at, r.content, zone=tz) == target_day),
        None,
    )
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
    infer_due_at: bool = True,
    commit: bool = True,
) -> tuple[Assignment, bool]:
    """Unified cross-channel learning task creator with same-study-day semantic deduplication.

    Returns (assignment, created: bool). When `created` is False, an equivalent same-day
    assignment already existed and is returned without duplicating it.
    """
    now = as_utc(published_at or datetime.now(timezone.utc))
    clean_subj = (subject or "数学").strip()[:16]
    clean_content = (content or "").strip()
    clean_pref = (page_ref or "").strip()[:64] or None

    lock_student_assignment_writes(db, family_id, student_id)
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
        if commit:
            db.commit()
        return dup, False

    smode = submission_mode if submission_mode in ("paper_next_day", "dingtalk_online", "photo_upload", "none", "unknown") else "paper_next_day"
    due_at = (
        compute_local_due_at(db, family_id, published_at=now, submission_mode=smode, content=clean_content)
        if infer_due_at else None
    )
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
        expires_at=(due_at or now) + timedelta(days=7),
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
