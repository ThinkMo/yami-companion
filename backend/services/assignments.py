from __future__ import annotations

from datetime import date, datetime, timedelta, timezone, tzinfo
import re
from typing import Optional

from sqlalchemy import select, update
from sqlalchemy.orm import Session

from backend.learning.dictation import get_pending_dictation
from backend.models import Assignment, DingTalkSyncState, PetProfile, Student
from backend.services.study_calendar import as_utc, family_zone, local_day
from backend.schemas import AssignmentOut, StudentAssignmentsOut


_ASSIGNMENT_DATE_LABEL = re.compile(
    r"^(?:(?P<prefix>【[^】]*】)\s*)?(?:(?P<year>\d{4})\s*[年\-/.]\s*)?"
    r"(?P<month>\d{1,2})\s*[月\-/.]\s*(?P<day>\d{1,2})"
    r"(?:\s*[日号]|(?!\d|\s*(?:题|[-/.]\s*\d)))"
)


def utcnow() -> datetime:
    return datetime.now(timezone.utc)


def resolve_assignment_local_date(
    published_at: Optional[datetime],
    content: str = "",
    *,
    tz_offset_min: int = -480,
    zone: Optional[tzinfo] = None,
    reference_now: Optional[datetime] = None,
) -> date:
    """Resolve the calendar date (in user's local timezone) an assignment belongs to.

    1. If content starts with an explicit date label (e.g. '11月19日数学：...', '2026-11-23 ...'),
       honor that teacher-specified date even if the message was synced later.
    2. Otherwise convert published_at (UTC) into local time using JS getTimezoneOffset() minutes
       (e.g. -480 for UTC+8 China).
    """
    ref_utc = reference_now or utcnow()
    zone = zone or timezone(-timedelta(minutes=tz_offset_min))
    published_day = local_day(published_at or ref_utc, zone)
    return assignment_day_and_body(content, published_day)[0]


def assignment_day_and_body(content: str, published_day: date) -> tuple[date, str]:
    """Return the study day and the content following a valid date label."""
    text = (content or "").strip()
    m = _ASSIGNMENT_DATE_LABEL.match(text)
    if m:
        body = (m["prefix"] or "") + text[m.end():].lstrip(" \t：:，,、")
        y = int(m["year"]) if m["year"] else published_day.year
        mo, dy = int(m["month"]), int(m["day"])
        try:
            if m["year"]:
                return date(y, mo, dy), body
            candidates = []
            for year in (y - 1, y, y + 1):
                try:
                    candidates.append(date(year, mo, dy))
                except ValueError:
                    continue
            return min(candidates, key=lambda d: abs((d - published_day).days)), body
        except ValueError:
            pass

    return published_day, text


def resolve_submission_status(assignment: Assignment) -> str:
    if assignment.submission_mode == "none":
        return "none"
    if not assignment.submissions:
        return "pending"
    # Highest source rank wins (parent_confirmed=30 > photo=20 > child=10); tie-break by latest created_at
    best = max(assignment.submissions, key=lambda e: (e.source_rank, e.created_at))
    return best.status


def to_assignment_out(a: Assignment, now: Optional[datetime] = None) -> AssignmentOut:
    return AssignmentOut(
        id=a.id,
        subject=a.subject,
        content=a.content,
        page_ref=a.page_ref,
        item_range=a.item_range,
        submission_mode=a.submission_mode,
        has_photo=any(
            (e.photo_object_key or "").startswith("capture/")
            and e.photo_expires_at and as_utc(e.photo_expires_at) > (now or utcnow())
            for e in a.submissions
        ),
        submission_status=resolve_submission_status(a),
        due_at=a.due_at,
        published_at=a.published_at,
        version=a.version,
        completed=a.completed,
        needs_parent_confirm=a.needs_parent_confirm,
        unclear_reason=a.unclear_reason,
        attachment_warning=a.attachment_warning,
    )


def get_student_assignments(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    subject: Optional[str] = None,
    now: Optional[datetime] = None,
    today_only: bool = False,
    tz_offset_min: Optional[int] = None,
) -> StudentAssignmentsOut:
    now = as_utc(now or utcnow())
    student = db.get(Student, student_id)
    if student is None or student.family_id != family_id:
        raise PermissionError("student_outside_family")

    stmt = (
        select(Assignment)
        .where(
            Assignment.family_id == family_id,
            Assignment.student_id == student_id,
            Assignment.expires_at > now,
        )
        .order_by(Assignment.published_at.asc())
    )
    if subject:
        stmt = stmt.where(Assignment.subject == subject)
    rows = list(db.scalars(stmt))

    if today_only:
        zone = family_zone(db, family_id, tz_offset_min)
        today_local = local_day(now, zone)
        rows = [
            a
            for a in rows
            if a.subject != "家校通知" and resolve_assignment_local_date(
                a.published_at,
                a.content,
                zone=zone,
                reference_now=now,
            )
            == today_local
        ]

    sync_states = list(
        db.scalars(
            select(DingTalkSyncState).where(
                DingTalkSyncState.family_id == family_id,
                DingTalkSyncState.student_id == student_id,
            )
        )
    )
    sync_status = "ok"
    last_sync_at: Optional[datetime] = None
    stale_warning: Optional[str] = None
    if sync_states:
        last_sync_at = max((s.last_success_at for s in sync_states if s.last_success_at), default=None)
        bad = [s for s in sync_states if s.status != "ok"]
        if bad:
            sync_status = bad[0].status
            ts = last_sync_at.strftime("%H:%M") if last_sync_at else "之前"
            stale_warning = f"清单更新到 {ts}，今天可能还没同步齐"

    return StudentAssignmentsOut(
        student_id=student.id,
        student_name=student.name,
        sync_status=sync_status,
        last_sync_at=last_sync_at,
        stale_warning=stale_warning,
        assignments=[to_assignment_out(a, now) for a in rows],
    )


def route_voice_assignment_query(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    utterance: str,
    now: Optional[datetime] = None,
) -> tuple[str, str, str, list[AssignmentOut], Optional[str]]:
    """Structured voice routing for '今天有什么作业', '数学做哪一页', '接下来做什么'."""
    text = utterance.strip()
    dictation = get_pending_dictation(db, student_id=student_id, family_id=family_id, now=now)
    dictation_note = f"还有1项{dictation.subject}听写待完成。" if dictation else ""
    target_subject: Optional[str] = None
    for subj in ("数学", "语文", "英语"):
        if subj in text:
            target_subject = subj
            break

    def _load_voice_assignments(subj: Optional[str] = None) -> StudentAssignmentsOut:
        return get_student_assignments(
            db, family_id=family_id, student_id=student_id, subject=subj, now=now, today_only=True
        )

    if "接下来" in text or "先做" in text:
        intent = "query_next"
        data = _load_voice_assignments()
        pending = [a for a in data.assignments if not a.completed and a.subject != "家校通知"]
        if pending:
            subjects = "、".join(a.subject for a in pending)
            next_prompt = f"。{dictation_note}你想先做哪一项？" if dictation_note else "，你想先做哪一科？"
            spoken = f"现在还有{subjects}没写完{next_prompt}"
        else:
            spoken = dictation_note or "今天的作业都已经标记写完啦，看看有没有待交的事项。"
        if data.stale_warning:
            spoken = f"{data.stale_warning}。{spoken}"
        return intent, spoken, "接下来做什么", pending, data.stale_warning

    if target_subject:
        intent = "query_subject"
        data = _load_voice_assignments(target_subject)
        pending_note = dictation_note if dictation and dictation.subject == target_subject else ""
        if not data.assignments:
            spoken = pending_note or f"今天还没有同步到{target_subject}作业。"
        else:
            parts = []
            for a in data.assignments:
                detail = " ".join(x for x in (a.page_ref, a.item_range) if x) or a.content
                if a.needs_parent_confirm:
                    detail += "（有待确认项）"
                parts.append(detail)
            spoken = f"{target_subject}是：{'；'.join(parts)}。{pending_note}"
        if data.stale_warning:
            spoken = f"{data.stale_warning}。{spoken}"
        return intent, spoken, f"{target_subject}作业", data.assignments, data.stale_warning

    intent = "query_today"
    data = _load_voice_assignments()
    hw_only = [a for a in data.assignments if a.subject != "家校通知"]
    if not hw_only:
        spoken = dictation_note or "今天还没有同步到作业。"
    else:
        items = []
        for a in hw_only:
            detail = " ".join(x for x in (a.page_ref, a.item_range) if x) or a.content
            items.append(f"{a.subject}{detail}")
        spoken = f"今天有{len(hw_only)}项作业：{'；'.join(items)}。{dictation_note}你想先做哪一科？"
    if data.stale_warning:
        spoken = f"{data.stale_warning}。{spoken}"
    return intent, spoken, "今天的作业", hw_only, data.stale_warning


def set_assignment_completed(db: Session, assignment: Assignment, completed: bool, now: datetime) -> int:
    """Apply completion and its one-time pet award in the caller's transaction."""
    from backend.rewards.pet_service import TASK_COIN_REWARDS, get_or_create_pet

    if not completed:
        assignment.completed = False
        assignment.completed_at = None
        return 0

    claim = db.execute(
        update(Assignment)
        .where(Assignment.id == assignment.id, Assignment.completion_rewarded.is_(False))
        .values(completion_rewarded=True)
    )
    assignment.completed = True
    assignment.completed_at = assignment.completed_at or now
    if not claim.rowcount:
        return 0
    db.execute(select(Student.id).where(Student.id == assignment.student_id).with_for_update())
    get_or_create_pet(db, family_id=assignment.family_id, student_id=assignment.student_id, now=now, commit=False)
    reward = TASK_COIN_REWARDS["homework_complete"]
    db.execute(
        update(PetProfile)
        .where(PetProfile.student_id == assignment.student_id)
        .values(coins=PetProfile.coins + reward, last_event_text=f"完成{assignment.subject}作业，赚到 {reward} 枚宠粮币！")
    )
    return reward
