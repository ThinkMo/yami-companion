"""Zero-dependency JSON-RPC 2.0 STDIO MCP Server for WorkBuddy & Desktop AI Agents.

Allows WorkBuddy (using its own built-in multimodal/chat models — zero extra API keys required!)
to directly manage Yami Learning Companion assignments, teacher praise, dictations, growth analytics,
and family migration bundles.

Usage:
    python -m backend.mcp_server
"""
from __future__ import annotations

from datetime import datetime, timedelta, timezone
import json
import sys
from typing import Any, Optional
import uuid

from sqlalchemy import select
from sqlalchemy.orm import Session

from backend.config import settings
from backend.db import SessionLocal, init_db
from backend.learning.dictation import create_dictation_session
from backend.models import Assignment, Family, GrowthRecord, Student
from backend.providers import get_capabilities
from backend.services.assignments import get_student_assignments
from backend.services.migration import export_family_bundle
from backend.services.wellbeing import build_growth_analytics

MCP_PROTOCOL_VERSION = "2024-11-05"

TOOLS: list[dict[str, Any]] = [
    {
        "name": "yami_get_capabilities",
        "description": "Inspect Yami backend deployment profile (workbuddy vs saas) and available capabilities.",
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
    },
    {
        "name": "yami_list_students",
        "description": "List all students in the configured Yami family.",
        "inputSchema": {
            "type": "object",
            "properties": {"family_id": {"type": "string", "description": "Family ID. Defaults to the configured family or the only initialized family."}},
        },
    },
    {
        "name": "yami_get_today_overview",
        "description": "Get today's assignments, completion progress, and pending items for a student.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "student_id": {"type": "string", "description": "Student ID (optional if family has 1 student)"},
                "family_id": {"type": "string"},
            },
        },
    },
    {
        "name": "yami_add_assignment",
        "description": "Create a homework assignment or school notice todo (use subject='家校通知' for notices/signatures).",
        "inputSchema": {
            "type": "object",
            "required": ["subject", "content"],
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
                "subject": {"type": "string", "description": "数学 / 语文 / 英语 / 科学 / 家校通知"},
                "content": {"type": "string", "description": "Concrete assignment or notice description"},
                "page_ref": {"type": "string"},
                "submission_mode": {
                    "type": "string",
                    "enum": ["paper_next_day", "dingtalk_online", "none", "unknown"],
                },
            },
        },
    },
    {
        "name": "yami_record_teacher_praise",
        "description": "Record teacher praise or classroom performance feedback into the student's growth profile.",
        "inputSchema": {
            "type": "object",
            "required": ["title", "content"],
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
                "title": {"type": "string"},
                "content": {"type": "string"},
                "teacher_name": {"type": "string"},
            },
        },
    },
    {
        "name": "yami_create_dictation",
        "description": "Create a voice dictation session for the student from an explicit word list (delivered to Mosaico).",
        "inputSchema": {
            "type": "object",
            "required": ["title", "words"],
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
                "title": {"type": "string"},
                "subject": {"type": "string", "default": "语文"},
                "words": {
                    "type": "array",
                    "items": {"type": "string"},
                    "description": "List of words/phrases to dictate",
                },
            },
        },
    },
    {
        "name": "yami_get_growth_summary",
        "description": "Get habit streaks, 7-day homework completion rate, teacher praise count, and emotion barometer.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
            },
        },
    },
    {
        "name": "yami_set_timetable",
        "description": "Save a student's weekly class timetable (weekdays '1'..'7' -> list of subjects) to combine with today's homework.",
        "inputSchema": {
            "type": "object",
            "required": ["schedule"],
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
                "schedule": {"type": "object", "description": "Map of weekday ('1'..'7') to list of subject names"},
            },
        },
    },
    {
        "name": "yami_create_routine",
        "description": "Create a scheduled reminder (e.g. school pickup, bag packing) delivered via DingTalk and/or Mosaico voice.",
        "inputSchema": {
            "type": "object",
            "required": ["title", "time_hhmm"],
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
                "title": {"type": "string"},
                "time_hhmm": {"type": "string", "description": "HH:MM in family local time, e.g. 17:10"},
                "days_of_week": {"type": "array", "items": {"type": "integer"}},
                "notify_dingtalk": {"type": "boolean", "default": True},
                "notify_mosaico": {"type": "boolean", "default": True},
            },
        },
    },
    {
        "name": "yami_record_unit_exam",
        "description": "Record a unit test paper result (score & weak points) to update curriculum mastery and queue review items.",
        "inputSchema": {
            "type": "object",
            "required": ["subject", "unit_index"],
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
                "subject": {"type": "string"},
                "unit_index": {"type": "integer"},
                "unit_title": {"type": "string"},
                "score": {"type": "integer"},
                "max_score": {"type": "integer", "default": 100},
                "weak_points": {"type": "array", "items": {"type": "string"}},
                "summary": {"type": "string"},
            },
        },
    },
    {
        "name": "yami_capture_device_photo",
        "description": "Foundational Camera Tool: trigger Mosaico V4L2 camera capture (requires camera_consent) and return the local JPEG path for WorkBuddy's multimodal model to inspect.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "student_id": {"type": "string"},
                "family_id": {"type": "string"},
                "purpose": {
                    "type": "string",
                    "enum": ["question", "desk_check", "submission", "raw"],
                    "default": "desk_check",
                },
                "timeout_seconds": {"type": "number", "default": 10.0},
            },
        },
    },
    {
        "name": "yami_export_family_bundle",
        "description": "Export a portable JSON migration bundle for moving family data between local WorkBuddy and Cloud SaaS.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "family_id": {"type": "string"},
                "include_conversations": {"type": "boolean", "default": False},
            },
        },
    },
]


def _resolve_family(db: Session, family_id: Optional[str]) -> Family:
    if family_id is not None:
        family = db.get(Family, family_id.strip())
        if family is None:
            raise ValueError("family_not_found")
        return family

    family = db.get(Family, settings.family_id.strip())
    if family is not None:
        return family

    families = db.scalars(select(Family).limit(2)).all()
    if not families:
        raise ValueError("no_family_initialized")
    if len(families) > 1:
        raise ValueError("family_id_required")
    return families[0]


def _resolve_family_and_student(
    db: Session,
    family_id: Optional[str],
    student_id: Optional[str],
) -> tuple[str, Student]:
    fid = _resolve_family(db, family_id).id
    if student_id is not None:
        stu = db.get(Student, student_id)
        if stu is None or stu.family_id != fid:
            raise ValueError("student_not_found_in_family")
        return fid, stu

    students = db.scalars(select(Student).where(Student.family_id == fid).limit(2)).all()
    if not students:
        raise ValueError("no_student_in_family")
    if len(students) > 1:
        raise ValueError("student_id_required")
    return fid, students[0]


def dispatch_tool_call(db: Session, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
    if name == "yami_get_capabilities":
        return get_capabilities()

    if name == "yami_list_students":
        fam = _resolve_family(db, arguments.get("family_id"))
        rows = list(db.scalars(select(Student).where(Student.family_id == fam.id).order_by(Student.created_at.asc())))
        return {
            "family_id": fam.id,
            "family_name": fam.name,
            "students": [
                {"id": s.id, "name": s.name, "grade": s.grade, "textbook_version": s.textbook_version}
                for s in rows
            ],
        }

    if name == "yami_get_today_overview":
        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        data = get_student_assignments(db, family_id=fid, student_id=stu.id, today_only=True)
        return {
            "family_id": fid,
            "student_id": stu.id,
            "student_name": stu.name,
            "assignments": [a.model_dump(mode="json") for a in data.assignments],
        }

    if name == "yami_add_assignment":
        from backend.services.task_ingestion import upsert_learning_task

        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        subject = str(arguments.get("subject") or "数学").strip()
        content = str(arguments.get("content") or "").strip()
        if len(content) < 2:
            raise ValueError("assignment_content_too_short")
        is_notice = subject == "家校通知"
        asg, created = upsert_learning_task(
            db,
            family_id=fid,
            student_id=stu.id,
            subject=subject,
            content=content,
            source_conversation_id="workbuddy_mcp",
            sender_id="workbuddy",
            sender_name="WorkBuddy",
            page_ref=(arguments.get("page_ref") or None),
            submission_mode=str(arguments.get("submission_mode") or ("unknown" if is_notice else "paper_next_day")),
            needs_parent_confirm=is_notice,
            unclear_reason="需家长确认或签字的家校通知" if is_notice else None,
            commit=True,
        )
        return {
            "created": created,
            "deduplicated": not created,
            "assignment_id": asg.id,
            "student_id": stu.id,
            "student_name": stu.name,
            "subject": asg.subject,
            "content": asg.content,
        }

    if name == "yami_record_teacher_praise":
        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        teacher = str(arguments.get("teacher_name") or "老师").strip()
        rec = GrowthRecord(
            id=f"gr_{uuid.uuid4().hex[:10]}",
            family_id=fid,
            student_id=stu.id,
            category="teacher_praise",
            title=str(arguments.get("title") or "老师表扬").strip(),
            content=str(arguments.get("content") or "").strip(),
            evidence=f"来源：WorkBuddy 录入（{teacher}）",
            verified=True,
        )
        db.add(rec)
        db.commit()
        return {"recorded": True, "growth_record_id": rec.id, "student_name": stu.name, "title": rec.title}

    if name == "yami_create_dictation":
        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        raw_words = arguments.get("words") or []
        word_pairs = [(str(w).strip(), "") for w in raw_words if str(w).strip()]
        if not word_pairs:
            raise ValueError("words_required")
        subj = "英语" if str(arguments.get("subject") or "").strip() == "英语" else "语文"
        sess = create_dictation_session(
            db,
            family_id=fid,
            student_id=stu.id,
            subject=subj,
            source="parent_dingtalk",
            title=str(arguments.get("title") or "语音听写").strip(),
            words=word_pairs,
        )
        return {
            "created": True,
            "session_id": sess.id,
            "student_name": stu.name,
            "title": sess.title,
            "word_count": len(sess.words),
        }

    if name == "yami_get_growth_summary":
        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        ga = build_growth_analytics(db, family_id=fid, student_id=stu.id)
        return {
            "student_id": stu.id,
            "student_name": stu.name,
            "habit_summary": ga.get("habit_summary"),
            "emotion_barometer": ga.get("emotion_barometer"),
            "teacher_praise_total": (ga.get("teacher_praise_board") or {}).get("total_count", 0),
        }

    if name == "yami_set_timetable":
        from backend.services.timetable import save_timetable

        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        return save_timetable(db, family_id=fid, student_id=stu.id, schedule=arguments.get("schedule") or {})

    if name == "yami_create_routine":
        from backend.services.routines import create_routine

        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        return create_routine(
            db,
            family_id=fid,
            student_id=stu.id,
            title=str(arguments.get("title") or ""),
            time_hhmm=str(arguments.get("time_hhmm") or ""),
            days_of_week=arguments.get("days_of_week"),
            notify_dingtalk=bool(arguments.get("notify_dingtalk", True)),
            notify_mosaico=bool(arguments.get("notify_mosaico", True)),
        )

    if name == "yami_record_unit_exam":
        from backend.services.unit_mastery import record_unit_exam_result

        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        return record_unit_exam_result(
            db,
            family_id=fid,
            student_id=stu.id,
            subject=str(arguments.get("subject") or "数学"),
            unit_index=int(arguments.get("unit_index") or 1),
            unit_title=str(arguments.get("unit_title") or ""),
            score=int(arguments["score"]) if arguments.get("score") is not None else None,
            max_score=int(arguments.get("max_score") or 100),
            weak_points=arguments.get("weak_points") if isinstance(arguments.get("weak_points"), list) else [],
            summary=str(arguments.get("summary") or ""),
            source_kind="exam_photo",
        )

    if name == "yami_capture_device_photo":
        from backend.services.camera_tool import capture_workbuddy_photo, save_temp_capture_file

        fid, stu = _resolve_family_and_student(db, arguments.get("family_id"), arguments.get("student_id"))
        purpose = str(arguments.get("purpose") or "desk_check").strip()
        if purpose not in ("question", "desk_check", "submission", "raw"):
            purpose = "desk_check"
        timeout_sec = float(arguments.get("timeout_seconds") or 10.0)
        cap = capture_workbuddy_photo(
            db,
            family_id=fid,
            student_id=stu.id,
            purpose=purpose,  # type: ignore[arg-type]
            timeout_seconds=timeout_sec,
        )
        img_path = None
        if cap.ok:
            img_path = save_temp_capture_file(
                db,
                family_id=fid,
                student_id=stu.id,
                image_bytes=cap.image_bytes,
                mime_type=cap.mime_type,
            )
        if img_path is None:
            return {
                "captured": False,
                "req_id": cap.req_id,
                "student_id": stu.id,
                "student_name": stu.name,
                "error": "camera_consent_required" if cap.ok else cap.error,
            }
        return {
            "captured": True,
            "req_id": cap.req_id,
            "student_id": stu.id,
            "student_name": stu.name,
            "purpose": purpose,
            "image_path": str(img_path),
            "mime_type": cap.mime_type,
            "bytes": len(cap.image_bytes),
            "captured_at": cap.captured_at,
        }

    if name == "yami_export_family_bundle":
        fid = _resolve_family(db, arguments.get("family_id")).id
        return export_family_bundle(
            db,
            fid,
            include_conversations=bool(arguments.get("include_conversations", False)),
        )

    raise ValueError(f"unknown_tool:{name}")


def handle_jsonrpc_message(db: Session, msg: dict[str, Any]) -> Optional[dict[str, Any]]:
    req_id = msg.get("id")
    method = msg.get("method")
    params = msg.get("params") or {}

    if method == "notifications/initialized":
        return None

    if method == "initialize":
        return {
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "protocolVersion": MCP_PROTOCOL_VERSION,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "yami-companion", "version": "0.2.0"},
            },
        }

    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}}

    if method == "tools/call":
        tool_name = str(params.get("name") or "")
        tool_args = params.get("arguments") or {}
        try:
            payload = dispatch_tool_call(db, tool_name, tool_args)
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(payload, ensure_ascii=False)}],
                    "isError": False,
                },
            }
        except Exception as exc:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps({"error": str(exc)}, ensure_ascii=False)}],
                    "isError": True,
                },
            }

    return {
        "jsonrpc": "2.0",
        "id": req_id,
        "error": {"code": -32601, "message": f"Method not found: {method}"},
    }


def main() -> None:
    init_db()
    for line in sys.stdin:
        raw = line.strip()
        if not raw:
            continue
        try:
            msg = json.loads(raw)
        except Exception:
            continue
        with SessionLocal() as db:
            resp = handle_jsonrpc_message(db, msg)
        if resp is not None:
            sys.stdout.write(json.dumps(resp, ensure_ascii=False) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
