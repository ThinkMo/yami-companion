from __future__ import annotations

from datetime import datetime, timedelta, timezone
import re
from typing import Any, Optional
import uuid

from sqlalchemy import select
from sqlalchemy.orm import Session

from backend.memory.service import write_learner_memory
from backend.models import GrowthRecord, ReviewItem, Student, UnitMasteryRecord

SUBJECT_TO_KEY = {
    "语文": "chinese",
    "数学": "math",
    "英语": "english",
    "科学": "science",
    "chinese": "chinese",
    "math": "math",
    "english": "english",
    "science": "science",
}

KEY_TO_SUBJECT = {
    "chinese": "语文",
    "math": "数学",
    "english": "英语",
    "science": "科学",
}

_CN_NUM = {"一": 1, "二": 2, "两": 2, "三": 3, "四": 4, "五": 5, "六": 6, "七": 7, "八": 8, "九": 9, "十": 10}


def extract_unit_index_from_text(text: str) -> Optional[int]:
    """Extract 1-based unit number from Chinese/English homework or exam text."""
    s = (text or "").strip()
    if not s:
        return None
    m = re.search(r"第\s*(\d{1,2})\s*单元", s)
    if m:
        return max(1, min(12, int(m.group(1))))
    m = re.search(r"第\s*([一二三四五六七八九十])\s*单元", s)
    if m and m.group(1) in _CN_NUM:
        return _CN_NUM[m.group(1)]
    m = re.search(r"\b(?:unit|u)\s*(\d{1,2})\b", s, re.IGNORECASE)
    if m:
        return max(1, min(12, int(m.group(1))))
    return None


def track_unit_progress_from_task(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    subject: str,
    content: str,
    page_ref: Optional[str] = None,
    commit: bool = False,
) -> Optional[UnitMasteryRecord]:
    """Automatically advance the student's current unit progress when homework mentions a unit."""
    skey = SUBJECT_TO_KEY.get((subject or "").strip().lower()) or SUBJECT_TO_KEY.get((subject or "").strip())
    if not skey:
        return None
    unit_idx = extract_unit_index_from_text(f"{page_ref or ''} {content}")
    if unit_idx is None:
        return None

    existing = db.scalar(
        select(UnitMasteryRecord).where(
            UnitMasteryRecord.family_id == family_id,
            UnitMasteryRecord.student_id == student_id,
            UnitMasteryRecord.subject_key == skey,
            UnitMasteryRecord.unit_index == unit_idx,
        )
    )
    if existing is not None:
        return existing

    rec = UnitMasteryRecord(
        id=f"um_{uuid.uuid4().hex[:10]}",
        family_id=family_id,
        student_id=student_id,
        subject_key=skey,
        unit_index=unit_idx,
        unit_title=f"第 {unit_idx} 单元",
        mastery_level="in_progress",
        weak_points=[],
        summary=f"根据作业同步自动跟踪至第 {unit_idx} 单元：{content[:60]}",
        source_kind="homework_auto",
    )
    db.add(rec)
    if commit:
        db.commit()
    else:
        db.flush()
    return rec


def record_unit_exam_result(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    subject: str,
    unit_index: int,
    unit_title: str = "",
    score: Optional[int] = None,
    max_score: int = 100,
    weak_points: Optional[list[str]] = None,
    summary: str = "",
    source_kind: str = "exam_photo",
    commit: bool = True,
) -> dict[str, Any]:
    """Record a unit test paper result (from DingTalk photo or parent input), update unit mastery,
    queue weak points into ReviewItem for next-day consolidation, and record Growth + LearnerMemory.
    """
    stu = db.get(Student, student_id)
    if stu is None or stu.family_id != family_id:
        raise PermissionError("student_outside_family")

    skey = SUBJECT_TO_KEY.get((subject or "").strip().lower()) or SUBJECT_TO_KEY.get((subject or "").strip()) or "math"
    subj_cn = KEY_TO_SUBJECT.get(skey, subject)
    uidx = max(1, min(12, int(unit_index)))
    clean_weak = [str(w).strip()[:120] for w in (weak_points or []) if str(w).strip()][:8]
    clean_max = max(1, int(max_score or 100))

    if score is not None:
        pct = float(score) / float(clean_max)
        if pct >= 0.90 and not clean_weak:
            mastery = "mastered"
        elif pct < 0.75 or len(clean_weak) >= 2:
            mastery = "needs_review"
        else:
            mastery = "in_progress"
    else:
        mastery = "needs_review" if clean_weak else "in_progress"

    rec = db.scalar(
        select(UnitMasteryRecord).where(
            UnitMasteryRecord.family_id == family_id,
            UnitMasteryRecord.student_id == student_id,
            UnitMasteryRecord.subject_key == skey,
            UnitMasteryRecord.unit_index == uidx,
        )
    )
    if rec is None:
        rec = UnitMasteryRecord(
            id=f"um_{uuid.uuid4().hex[:10]}",
            family_id=family_id,
            student_id=student_id,
            subject_key=skey,
            unit_index=uidx,
        )
        db.add(rec)

    rec.unit_title = (unit_title or "").strip()[:120] or f"第 {uidx} 单元"
    rec.score = int(score) if score is not None else rec.score
    rec.max_score = clean_max
    rec.mastery_level = mastery
    rec.weak_points = clean_weak
    rec.summary = (summary or "").strip()[:400] or (
        f"{subj_cn}{rec.unit_title}测验" + (f" {rec.score}/{clean_max} 分" if rec.score is not None else "")
    )
    rec.source_kind = source_kind

    now = datetime.now(timezone.utc)
    queued_reviews = 0
    for wp in clean_weak:
        db.add(
            ReviewItem(
                id=f"rev_{uuid.uuid4().hex[:10]}",
                family_id=family_id,
                student_id=student_id,
                topic_id=f"{subj_cn}·{rec.unit_title}",
                problem_id=wp[:64],
                method_note=f"单元卷薄弱点巩固：{wp}",
                due_at=now + timedelta(days=1),
                status="scheduled",
            )
        )
        queued_reviews += 1

    # Record into Growth timeline + LearnerMemory for future tutoring awareness
    score_str = f"（{rec.score}/{clean_max}分）" if rec.score is not None else ""
    weak_str = f"；薄弱点：{'、'.join(clean_weak)}" if clean_weak else "；整体掌握扎实"
    gr = GrowthRecord(
        id=f"gr_ex_{uuid.uuid4().hex[:10]}",
        family_id=family_id,
        student_id=student_id,
        category="knowledge",
        topic_id=f"{skey}_unit_{uidx}",
        title=f"{subj_cn}{rec.unit_title}测验掌握记录{score_str}",
        content=f"{rec.summary}{weak_str}",
        evidence=f"来源：{'家长拍照录入单元卷' if source_kind == 'exam_photo' else '家长/系统记录'}",
        source_kind=source_kind,
        verified=True,
    )
    db.add(gr)
    if clean_weak:
        write_learner_memory(
            db,
            family_id=family_id,
            student_id=student_id,
            kind="strategy",
            topic_id=f"{skey}_unit_{uidx}",
            summary=f"{subj_cn}{rec.unit_title}薄弱点：{'、'.join(clean_weak[:3])}",
            source_event_id=gr.id,
        )

    if commit:
        db.commit()
    else:
        db.flush()

    return {
        "id": rec.id,
        "subject_key": rec.subject_key,
        "subject": subj_cn,
        "unit_index": rec.unit_index,
        "unit_title": rec.unit_title,
        "score": rec.score,
        "max_score": rec.max_score,
        "mastery_level": rec.mastery_level,
        "weak_points": rec.weak_points,
        "summary": rec.summary,
        "queued_review_items": queued_reviews,
    }


def resolve_assignment_unit(
    student: Optional[Student],
    subject: str,
    content: str,
    page_ref: Optional[str] = None,
) -> Optional[dict[str, Any]]:
    """Map an assignment/practice item to a real curriculum unit (index + title) for the student."""
    if student is None:
        return None
    skey = SUBJECT_TO_KEY.get((subject or "").strip().lower()) or SUBJECT_TO_KEY.get((subject or "").strip())
    if not skey:
        return None

    from backend.services.textbook_catalog import get_student_textbook_curriculum

    text = f"{page_ref or ''} {content or ''}".strip()
    explicit_idx = extract_unit_index_from_text(text)

    try:
        curriculum = get_student_textbook_curriculum(grade=student.grade, textbook_version_raw=student.textbook_version)
    except Exception:
        curriculum = []

    sub_data = next((c for c in curriculum if c.get("subject_key") == skey), None)
    units = (sub_data or {}).get("units") or []

    if explicit_idx is not None:
        matched = next((u for u in units if u.get("unit_index") == explicit_idx), None)
        title = matched["title"] if matched else f"第{explicit_idx}单元"
        return {
            "unit_index": explicit_idx,
            "unit_title": title,
            "unit_label": f"第{explicit_idx}单元 · {title}" if matched else f"第{explicit_idx}单元",
        }

    # Match by unit title or lesson title when no explicit "第X单元" is written
    for u in units:
        u_title = str(u.get("title") or "").strip()
        if len(u_title) >= 2 and u_title in text:
            return {
                "unit_index": u["unit_index"],
                "unit_title": u_title,
                "unit_label": f"第{u['unit_index']}单元 · {u_title}",
            }
        for lesson in u.get("lessons") or []:
            ls = str(lesson).strip()
            if len(ls) >= 2 and ls in text:
                return {
                    "unit_index": u["unit_index"],
                    "unit_title": u_title,
                    "unit_label": f"第{u['unit_index']}单元 · {u_title}",
                }
    return None


def list_unit_mastery(db: Session, family_id: str, student_id: str) -> list[dict[str, Any]]:
    rows = list(
        db.scalars(
            select(UnitMasteryRecord)
            .where(
                UnitMasteryRecord.family_id == family_id,
                UnitMasteryRecord.student_id == student_id,
            )
            .order_by(UnitMasteryRecord.subject_key.asc(), UnitMasteryRecord.unit_index.asc())
        )
    )
    return [
        {
            "id": r.id,
            "subject_key": r.subject_key,
            "subject": KEY_TO_SUBJECT.get(r.subject_key, r.subject_key),
            "unit_index": r.unit_index,
            "unit_title": r.unit_title,
            "score": r.score,
            "max_score": r.max_score,
            "mastery_level": r.mastery_level,
            "weak_points": list(r.weak_points or []),
            "summary": r.summary,
            "source_kind": r.source_kind,
            "updated_at": r.updated_at.isoformat() if r.updated_at else None,
        }
        for r in rows
    ]
