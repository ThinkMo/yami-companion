from __future__ import annotations

from datetime import datetime, timezone
from typing import Any, Optional
import uuid

from sqlalchemy import literal, select, update
from sqlalchemy.orm import Session

from backend.models import (
    Assignment,
    ConversationTurn,
    CustomTask,
    DailyHomeworkArchive,
    Family,
    GrowthRecord,
    LearnerMemory,
    MemoryOutbox,
    PetProfile,
    ReviewItem,
    Student,
    StudentSkillConfig,
)

BUNDLE_SCHEMA_VERSION = 1


def _iso(dt: Optional[datetime]) -> Optional[str]:
    if dt is None:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    return dt.isoformat()


def _parse_dt(val: Optional[str], fallback: datetime) -> datetime:
    if not val:
        return fallback
    try:
        dt = datetime.fromisoformat(val.replace("Z", "+00:00"))
        return dt if dt.tzinfo is not None else dt.replace(tzinfo=timezone.utc)
    except Exception:
        return fallback


def _scoped_id(prefix: str, family_id: str, source_scope: str, old_id: str) -> str:
    digest = uuid.uuid5(uuid.NAMESPACE_URL, f"{family_id}:{source_scope}:{prefix}:{old_id}").hex[:16]
    return f"{prefix}_{digest}"


def export_family_bundle(
    db: Session,
    family_id: str,
    *,
    include_conversations: bool = False,
) -> dict[str, Any]:
    """Export portable family state for local WorkBuddy <-> Cloud SaaS migration.

    Intentionally excludes auth sessions, device tokens, pairing codes, and third-party secrets.
    """
    fam = db.get(Family, family_id)
    if fam is None:
        raise ValueError("family_not_found")

    now = datetime.now(timezone.utc)
    students = list(
        db.scalars(select(Student).where(Student.family_id == family_id).order_by(Student.created_at.asc()))
    )
    pets = list(db.scalars(select(PetProfile).where(PetProfile.family_id == family_id)))
    assignments = list(
        db.scalars(
            select(Assignment).where(
                Assignment.family_id == family_id,
                Assignment.expires_at > now,
            )
        )
    )
    student_ids = [s.id for s in students]
    archives = (
        list(db.scalars(select(DailyHomeworkArchive).where(DailyHomeworkArchive.student_id.in_(student_ids))))
        if student_ids
        else []
    )
    growth_rows = list(
        db.scalars(
            select(GrowthRecord).where(
                GrowthRecord.family_id == family_id,
                GrowthRecord.deleted.is_(False),
            )
        )
    )
    custom_tasks = list(
        db.scalars(
            select(CustomTask).where(
                CustomTask.family_id == family_id,
                CustomTask.status != "deleted",
            )
        )
    )
    review_items = list(db.scalars(select(ReviewItem).where(ReviewItem.family_id == family_id)))
    memories = list(
        db.scalars(
            select(LearnerMemory).where(
                LearnerMemory.family_id == family_id,
                LearnerMemory.active.is_(True),
            )
        )
    )
    skills = list(db.scalars(select(StudentSkillConfig).where(StudentSkillConfig.family_id == family_id)))

    conversations: list[dict[str, Any]] = []
    if include_conversations:
        conv_rows = list(
            db.scalars(
                select(ConversationTurn)
                .where(ConversationTurn.family_id == family_id)
                .order_by(ConversationTurn.created_at.desc())
                .limit(500)
            )
        )
        conversations = [
            {
                "id": c.id,
                "student_id": c.student_id,
                "skill_name": c.skill_name,
                "user_text": c.user_text,
                "assistant_text": c.assistant_text,
                "created_at": _iso(c.created_at),
            }
            for c in reversed(conv_rows)
        ]

    return {
        "schema_version": BUNDLE_SCHEMA_VERSION,
        "bundle_id": f"bnd_{uuid.uuid4().hex[:16]}",
        "exported_at": now.isoformat(),
        "family": {
            "name": fam.name,
            "timezone": fam.timezone,
            "quiet_start_hour": fam.quiet_start_hour,
            "quiet_end_hour": fam.quiet_end_hour,
        },
        "students": [
            {
                "id": s.id,
                "name": s.name,
                "grade": s.grade,
                "textbook_version": s.textbook_version,
                "camera_consent": bool(s.camera_consent),
                "voiceprint_consent": bool(s.voiceprint_consent),
            }
            for s in students
        ],
        "pets": [
            {
                "student_id": p.student_id,
                "species": p.species,
                "breed": p.breed,
                "pet_name": p.pet_name,
                "habitat_lv": p.habitat_lv,
                "level": p.level,
                "exp": p.exp,
                "coins": p.coins,
                "hunger": p.hunger,
                "happiness": p.happiness,
                "is_runaway": bool(p.is_runaway),
                "last_care_at": _iso(p.last_care_at),
            }
            for p in pets
        ],
        "assignments": [
            {
                "id": a.id,
                "student_id": a.student_id,
                "source_conversation_id": a.source_conversation_id,
                "source_message_id": a.source_message_id,
                "sender_id": a.sender_id,
                "sender_name": a.sender_name,
                "subject": a.subject,
                "content": a.content,
                "page_ref": a.page_ref,
                "item_range": a.item_range,
                "submission_mode": a.submission_mode,
                "completed": bool(a.completed),
                "completion_rewarded": bool(a.completion_rewarded),
                "needs_parent_confirm": bool(a.needs_parent_confirm),
                "unclear_reason": a.unclear_reason,
                "published_at": _iso(a.published_at),
                "due_at": _iso(a.due_at),
                "expires_at": _iso(a.expires_at),
            }
            for a in assignments
        ],
        "daily_homework_archives": [
            {
                "student_id": ar.student_id,
                "study_day": ar.study_day,
                "total": ar.total,
                "completed": ar.completed,
            }
            for ar in archives
        ],
        "growth_records": [
            {
                "id": g.id,
                "student_id": g.student_id,
                "category": g.category,
                "title": g.title,
                "content": g.content,
                "evidence": g.evidence,
                "verified": bool(g.verified),
                "created_at": _iso(g.created_at),
            }
            for g in growth_rows
        ],
        "custom_tasks": [
            {
                "id": t.id,
                "student_id": t.student_id,
                "title": t.title,
                "cadence": t.cadence,
                "status": t.status,
                "streak_days": t.streak_days,
                "last_completed_date": t.last_completed_date,
            }
            for t in custom_tasks
        ],
        "review_items": [
            {
                "id": r.id,
                "student_id": r.student_id,
                "topic_id": r.topic_id,
                "problem_id": r.problem_id,
                "method_note": r.method_note,
                "status": r.status,
                "due_at": _iso(r.due_at),
            }
            for r in review_items
        ],
        "learner_memories": [
            {
                "id": m.id,
                "student_id": m.student_id,
                "kind": m.kind,
                "topic_id": m.topic_id,
                "summary": m.summary,
            }
            for m in memories
        ],
        "skill_configs": [
            {
                "id": sc.id,
                "student_id": sc.student_id,
                "skill_name": sc.skill_name,
                "enabled": bool(sc.enabled),
                "lifecycle_status": sc.lifecycle_status,
                "invocation_count": sc.invocation_count,
            }
            for sc in skills
        ],
        "conversations": conversations,
    }


def import_family_bundle(
    db: Session,
    target_family_id: str,
    bundle: dict[str, Any],
) -> dict[str, Any]:
    """Idempotently import a family bundle into target_family_id with tenant-safe ID remapping."""
    if not isinstance(bundle, dict) or int(bundle.get("schema_version") or 0) != BUNDLE_SCHEMA_VERSION:
        raise ValueError("unsupported_bundle_schema_version")
    bundle_id = str(bundle.get("bundle_id") or "").strip()
    if not bundle_id:
        raise ValueError("missing_bundle_id")

    # Serialize imports to the same household before testing which rows exist.
    # A write lock also covers SQLite, where SELECT FOR UPDATE is unavailable.
    locked = db.execute(update(Family).where(Family.id == target_family_id).values(timezone=Family.timezone))
    if not locked.rowcount:
        raise ValueError("target_family_not_found")
    fam = db.get(Family, target_family_id)

    now = datetime.now(timezone.utc)
    fam_meta = bundle.get("family") or {}
    if fam_meta.get("timezone"):
        fam.timezone = str(fam_meta["timezone"])[:64]
    if fam_meta.get("quiet_start_hour") is not None:
        fam.quiet_start_hour = int(fam_meta["quiet_start_hour"])
    if fam_meta.get("quiet_end_hour") is not None:
        fam.quiet_end_hour = int(fam_meta["quiet_end_hour"])

    existing_students = {
        s.name: s
        for s in db.scalars(select(Student).where(Student.family_id == target_family_id))
    }
    student_map: dict[str, str] = {}
    seen_ids: set[str] = set()

    def new_record_id(model, prefix: str, item: dict[str, Any]) -> Optional[str]:
        source_id = str(item.get("id") or "")
        source_student = str(item.get("student_id") or "")
        record_id = _scoped_id(prefix, target_family_id, f"student:{source_student}", source_id)
        legacy_id = _scoped_id(prefix, target_family_id, bundle_id, source_id)
        if record_id in seen_ids or db.get(model, record_id) is not None or db.get(model, legacy_id) is not None:
            return None
        seen_ids.add(record_id)
        return record_id

    counts = {
        "students": 0,
        "pets": 0,
        "assignments": 0,
        "daily_homework_archives": 0,
        "growth_records": 0,
        "custom_tasks": 0,
        "review_items": 0,
        "learner_memories": 0,
        "skill_configs": 0,
        "conversations": 0,
    }

    for item in bundle.get("students") or []:
        old_sid = str(item.get("id") or "")
        if not old_sid or old_sid in student_map:
            continue
        name = str(item.get("name") or "小禾").strip()
        new_sid = _scoped_id("stu", target_family_id, "student", old_sid or name)
        legacy_sid = _scoped_id("stu", target_family_id, bundle_id, old_sid or name)
        matched = db.get(Student, new_sid) or db.get(Student, legacy_sid) or existing_students.get(name)
        if matched is not None:
            matched.grade = int(item.get("grade") or matched.grade)
            matched.textbook_version = str(item.get("textbook_version") or matched.textbook_version)
            student_map[old_sid] = matched.id
            continue
        db.add(
            Student(
                id=new_sid,
                family_id=target_family_id,
                name=name,
                grade=max(1, min(9, int(item.get("grade") or 4))),
                textbook_version=str(item.get("textbook_version") or "人教版"),
                graphiti_group_id=f"grp_{uuid.uuid5(uuid.NAMESPACE_URL, new_sid).hex[:12]}",
                camera_consent=bool(item.get("camera_consent", False)),
                voiceprint_consent=bool(item.get("voiceprint_consent", False)),
            )
        )
        counts["students"] += 1
        student_map[old_sid] = new_sid

    for p in bundle.get("pets") or []:
        new_sid = student_map.get(str(p.get("student_id") or ""))
        if not new_sid:
            continue
        existing_pet = db.get(PetProfile, new_sid)
        if existing_pet is None:
            db.add(
                PetProfile(
                    student_id=new_sid,
                    family_id=target_family_id,
                    species=str(p.get("species") or "dog"),
                    breed=str(p.get("breed") or "golden"),
                    pet_name=str(p.get("pet_name") or "芽米"),
                    habitat_lv=int(p.get("habitat_lv") or 1),
                    level=int(p.get("level") or 1),
                    exp=int(p.get("exp") or 0),
                    coins=int(p.get("coins") or 0),
                    hunger=int(p.get("hunger") or 75),
                    happiness=int(p.get("happiness") or 80),
                    is_runaway=bool(p.get("is_runaway", False)),
                    last_care_at=_parse_dt(p.get("last_care_at"), now),
                )
            )
            counts["pets"] += 1
        else:
            existing_pet.species = str(p.get("species") or existing_pet.species)
            existing_pet.breed = str(p.get("breed") or existing_pet.breed)
            existing_pet.pet_name = str(p.get("pet_name") or existing_pet.pet_name)
            existing_pet.habitat_lv = max(existing_pet.habitat_lv, int(p.get("habitat_lv") or 1))
            existing_pet.level = max(existing_pet.level, int(p.get("level") or 1))
            existing_pet.exp = max(existing_pet.exp, int(p.get("exp") or 0))
            existing_pet.coins = max(existing_pet.coins, int(p.get("coins") or 0))

    for a in bundle.get("assignments") or []:
        new_sid = student_map.get(str(a.get("student_id") or ""))
        if not new_sid:
            continue
        new_aid = new_record_id(Assignment, "asg", a)
        if new_aid is None:
            continue
        source_conversation = str(a.get("source_conversation_id") or "migration_bundle")
        sender = str(a.get("sender_id") or "migration")
        subject = str(a.get("subject") or "数学")
        content = str(a.get("content") or "")
        published_at = _parse_dt(a.get("published_at"), now)
        migration_source = f"mig_origin_{new_aid}"
        legacy = db.scalar(select(Assignment).where(
            Assignment.family_id == target_family_id,
            Assignment.student_id == new_sid,
            Assignment.source_conversation_id == source_conversation,
            Assignment.source_message_id == migration_source,
        ))
        if legacy is not None:
            continue
        # Older imports discarded the original assignment ID. Adopt an existing
        # imported row only when its source and original task fields match.
        legacy_matches = db.scalars(select(Assignment).where(
            Assignment.family_id == target_family_id,
            Assignment.student_id == new_sid,
            Assignment.source_conversation_id == source_conversation,
            Assignment.source_message_id == literal("mig_") + Assignment.id,
            Assignment.sender_id == sender,
            Assignment.published_at == published_at,
            Assignment.subject == subject,
            Assignment.content == content,
            Assignment.page_ref == a.get("page_ref"),
            Assignment.item_range == a.get("item_range"),
        ).limit(2)).all()
        if len(legacy_matches) == 1:
            legacy_matches[0].source_message_id = migration_source
            db.flush()
            continue
        db.add(
            Assignment(
                id=new_aid,
                family_id=target_family_id,
                student_id=new_sid,
                source_conversation_id=source_conversation,
                source_message_id=migration_source,
                sender_id=sender,
                sender_name=str(a.get("sender_name") or ""),
                subject=subject,
                content=content,
                page_ref=a.get("page_ref"),
                item_range=a.get("item_range"),
                submission_mode=str(a.get("submission_mode") or "paper_next_day"),
                completed=bool(a.get("completed", False)),
                completion_rewarded=bool(a.get("completion_rewarded", False)),
                needs_parent_confirm=bool(a.get("needs_parent_confirm", False)),
                unclear_reason=a.get("unclear_reason"),
                published_at=published_at,
                due_at=_parse_dt(a.get("due_at"), now) if a.get("due_at") else None,
                expires_at=_parse_dt(a.get("expires_at"), now),
            )
        )
        counts["assignments"] += 1

    for ar in bundle.get("daily_homework_archives") or []:
        new_sid = student_map.get(str(ar.get("student_id") or ""))
        study_day = str(ar.get("study_day") or "")
        if not new_sid or not study_day:
            continue
        existing_ar = db.get(DailyHomeworkArchive, (new_sid, study_day))
        if existing_ar is None:
            db.add(
                DailyHomeworkArchive(
                    student_id=new_sid,
                    study_day=study_day,
                    total=int(ar.get("total") or 0),
                    completed=int(ar.get("completed") or 0),
                )
            )
            counts["daily_homework_archives"] += 1

    for g in bundle.get("growth_records") or []:
        new_sid = student_map.get(str(g.get("student_id") or ""))
        if not new_sid:
            continue
        new_gid = new_record_id(GrowthRecord, "gr", g)
        if new_gid is None:
            continue
        db.add(
            GrowthRecord(
                id=new_gid,
                family_id=target_family_id,
                student_id=new_sid,
                category=str(g.get("category") or "habit"),
                title=str(g.get("title") or ""),
                content=str(g.get("content") or ""),
                evidence=str(g.get("evidence") or ""),
                verified=bool(g.get("verified", False)),
                created_at=_parse_dt(g.get("created_at"), now),
            )
        )
        counts["growth_records"] += 1

    for t in bundle.get("custom_tasks") or []:
        new_sid = student_map.get(str(t.get("student_id") or ""))
        if not new_sid:
            continue
        new_tid = new_record_id(CustomTask, "tsk", t)
        if new_tid is None:
            continue
        db.add(
            CustomTask(
                id=new_tid,
                family_id=target_family_id,
                student_id=new_sid,
                title=str(t.get("title") or ""),
                cadence=str(t.get("cadence") or "daily"),
                status=str(t.get("status") or "active"),
                streak_days=int(t.get("streak_days") or 0),
                last_completed_date=t.get("last_completed_date") or t.get("last_done_date"),
            )
        )
        counts["custom_tasks"] += 1

    for r in bundle.get("review_items") or []:
        new_sid = student_map.get(str(r.get("student_id") or ""))
        if not new_sid:
            continue
        new_rid = new_record_id(ReviewItem, "rev", r)
        if new_rid is None:
            continue
        db.add(
            ReviewItem(
                id=new_rid,
                family_id=target_family_id,
                student_id=new_sid,
                topic_id=str(r.get("topic_id") or "review"),
                problem_id=str(r.get("problem_id") or ""),
                method_note=str(r.get("method_note") or ""),
                status=str(r.get("status") or "scheduled"),
                due_at=_parse_dt(r.get("due_at"), now),
            )
        )
        counts["review_items"] += 1

    for m in bundle.get("learner_memories") or []:
        new_sid = student_map.get(str(m.get("student_id") or ""))
        if not new_sid:
            continue
        new_mid = new_record_id(LearnerMemory, "mem", m)
        if new_mid is None:
            continue
        db.add(
            LearnerMemory(
                id=new_mid,
                family_id=target_family_id,
                student_id=new_sid,
                kind=str(m.get("kind") or "preference"),
                topic_id=m.get("topic_id"),
                summary=str(m.get("summary") or ""),
                active=True,
            )
        )
        db.add(
            MemoryOutbox(
                memory_id=new_mid,
                student_id=new_sid,
                op="upsert",
            )
        )
        counts["learner_memories"] += 1

    for sc in bundle.get("skill_configs") or []:
        new_sid = student_map.get(str(sc.get("student_id") or ""))
        skill_name = str(sc.get("skill_name") or "")
        if not new_sid or not skill_name:
            continue
        existing_sc = db.scalar(
            select(StudentSkillConfig).where(
                StudentSkillConfig.student_id == new_sid,
                StudentSkillConfig.skill_name == skill_name,
            )
        )
        if existing_sc is None:
            db.add(
                StudentSkillConfig(
                    id=_scoped_id("skc", target_family_id, bundle_id, f"{new_sid}:{skill_name}"),
                    family_id=target_family_id,
                    student_id=new_sid,
                    skill_name=skill_name,
                    enabled=bool(sc.get("enabled", True)),
                    lifecycle_status=str(sc.get("lifecycle_status") or "active"),
                    invocation_count=int(sc.get("invocation_count") or 0),
                )
            )
            counts["skill_configs"] += 1

    for c in bundle.get("conversations") or []:
        new_sid = student_map.get(str(c.get("student_id") or ""))
        if not new_sid:
            continue
        new_cid = new_record_id(ConversationTurn, "cnv", c)
        if new_cid is None:
            continue
        db.add(
            ConversationTurn(
                id=new_cid,
                family_id=target_family_id,
                student_id=new_sid,
                skill_name=str(c.get("skill_name") or "chat-companion"),
                user_text=str(c.get("user_text") or ""),
                assistant_text=str(c.get("assistant_text") or ""),
                created_at=_parse_dt(c.get("created_at"), now),
            )
        )
        counts["conversations"] += 1

    db.commit()
    return {
        "imported": True,
        "bundle_id": bundle_id,
        "target_family_id": target_family_id,
        "student_map": student_map,
        "counts": counts,
    }
