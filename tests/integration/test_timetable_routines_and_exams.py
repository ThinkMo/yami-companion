from __future__ import annotations

from datetime import datetime, timezone
import json
from sqlalchemy import select

from backend.mcp_server import handle_jsonrpc_message
from backend.models import GrowthRecord, ParentNotification, Reminder, ReviewItem, UnitMasteryRecord
from backend.services.routines import evaluate_due_routines
from backend.services.task_ingestion import upsert_learning_task
from backend.services.unit_mastery import record_unit_exam_result


def _register(client, account: str):
    res = client.post(
        "/v1/auth/register",
        json={"account": account, "password": "testing-only", "first_student_name": "元宝", "first_student_grade": 4},
    ).json()
    return {"Authorization": "Bearer " + res["access_token"]}, res["family"]["id"], res["default_student"]["id"]


def test_timetable_combines_with_today_homework_and_prep_hints(client, db_session, monkeypatch):
    headers, fid, sid = _register(client, "tt_parent")

    # Save Monday-Friday timetable
    put = client.put(
        f"/v1/guardian/students/{sid}/timetable",
        headers=headers,
        json={
            "schedule": {
                "1": ["语文", "数学", "英语", "体育"],
                "2": ["数学", "语文", "科学", "美术"],
                "3": ["语文", "数学", "英语", "体育"],
                "4": ["数学", "语文", "科学", "音乐"],
                "5": ["语文", "数学", "英语", "体育"],
            }
        },
    )
    assert put.status_code == 200
    assert put.json()["schedule"]["2"] == ["数学", "语文", "科学", "美术"]

    # Add math homework on Monday (2026-11-30) -> Tuesday has 数学, 科学, 美术
    mon = datetime(2026, 11, 30, 10, 0, tzinfo=timezone.utc)
    monkeypatch.setattr("backend.services.assignments.utcnow", lambda: mon)
    upsert_learning_task(
        db_session,
        family_id=fid,
        student_id=sid,
        subject="数学",
        content="第3单元三位数乘两位数练习册P48",
        source_conversation_id="cid_tt",
        sender_id="teacher_wang",
        published_at=mon,
    )

    today = client.get(f"/v1/guardian/students/{sid}/today?target_date=2026-11-30", headers=headers)
    assert today.status_code == 200
    tt = today.json()["timetable"]
    assert tt["has_timetable"] is True
    assert "数学" in tt["priority_subjects"]
    assert any("优先完成" in h for h in tt["prep_hints"])
    assert any("美术" in h or "科学" in h for h in tt["prep_hints"])

    # Homework mentioning "第3单元" also auto-tracked unit progress!
    um = db_session.scalar(
        select(UnitMasteryRecord).where(
            UnitMasteryRecord.student_id == sid,
            UnitMasteryRecord.subject_key == "math",
            UnitMasteryRecord.unit_index == 3,
        )
    )
    assert um is not None and um.mastery_level == "in_progress"


def test_scheduled_routine_fires_dingtalk_and_mosaico_once_per_day(client, db_session):
    headers, fid, sid = _register(client, "rtn_parent")

    created = client.post(
        "/v1/guardian/routines",
        headers=headers,
        json={
            "student_id": sid,
            "title": "去校门口接元宝放学",
            "time_hhmm": "17:10",
            "days_of_week": [1, 2, 3, 4, 5],
            "notify_dingtalk": True,
            "notify_mosaico": True,
        },
    )
    assert created.status_code == 200
    rid = created.json()["id"]

    # Tuesday 2026-12-01 17:12 CST = 09:12 UTC -> inside [17:10, 17:25] fire window
    tue_1712 = datetime(2026, 12, 1, 9, 12, tzinfo=timezone.utc)
    r1 = evaluate_due_routines(db_session, now=tue_1712)
    assert r1["fired"] == 1 and r1["dingtalk_sent"] == 0 and r1["mosaico_sent"] == 0
    assert r1["mosaico_queued"] == 1

    # Calling again 2 minutes later MUST NOT double-fire
    r2 = evaluate_due_routines(db_session, now=datetime(2026, 12, 1, 9, 14, tzinfo=timezone.utc))
    assert r2["fired"] == 0

    # Verify both DingTalk ParentNotification and Mosaico Reminder were created
    notifs = list(db_session.scalars(select(ParentNotification).where(ParentNotification.family_id == fid)))
    rems = list(db_session.scalars(select(Reminder).where(Reminder.family_id == fid, Reminder.student_id == sid)))
    assert any("接元宝放学" in n.summary for n in notifs)
    assert any("接元宝放学" in r.anchor_label for r in rems)
    assert notifs[0].status == "no_webhook"
    assert rems[0].status == "candidate"

    # Removing the routine cancels any queued announcement.
    assert client.delete(f"/v1/guardian/routines/{rid}", headers=headers).status_code == 200
    db_session.refresh(rems[0])
    assert rems[0].status == "cancelled"


def test_unit_exam_photo_updates_growth_mastery_and_queues_weak_point_reviews(client, db_session):
    headers, fid, sid = _register(client, "exam_parent")

    # Record a math unit 3 exam paper with 82/100 and 2 weak points (via API or DingTalk/MCP)
    resp = client.post(
        f"/v1/guardian/students/{sid}/unit-exams",
        headers=headers,
        json={
            "subject": "数学",
            "unit_index": 3,
            "unit_title": "第3单元 角的度量",
            "score": 82,
            "max_score": 100,
            "weak_points": ["量角器内外圈读数混淆", "平角与周角关系计算"],
            "summary": "计算题全对，量角器读数失分较多",
            "source_kind": "exam_photo",
        },
    )
    assert resp.status_code == 200
    body = resp.json()
    assert body["mastery_level"] == "needs_review"
    assert body["queued_review_items"] == 2

    # Weak points automatically queued into ReviewItem for next-day consolidation
    revs = list(db_session.scalars(select(ReviewItem).where(ReviewItem.student_id == sid)))
    assert len(revs) == 2

    # GrowthRecord automatically logged
    grs = list(db_session.scalars(select(GrowthRecord).where(GrowthRecord.student_id == sid)))
    assert any("82/100" in g.title for g in grs)

    # Growth Analytics curriculum_progress reflects the real exam score & weak points!
    ga = client.get(f"/v1/guardian/students/{sid}/growth/analytics", headers=headers).json()
    math_sub = next(c for c in ga["curriculum_progress"] if c["subject_key"] == "math")
    u3 = next(u for u in math_sub["units"] if u["unit_index"] == 3)
    assert u3["status"] == "needs_review"
    assert u3["score"] == 82
    assert len(u3["weak_points"]) == 2

    # WorkBuddy MCP also exposes the 3 new tools cleanly
    list_resp = handle_jsonrpc_message(db_session, {"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {}})
    names = {t["name"] for t in list_resp["result"]["tools"]}
    assert {"yami_set_timetable", "yami_create_routine", "yami_record_unit_exam"}.issubset(names)
