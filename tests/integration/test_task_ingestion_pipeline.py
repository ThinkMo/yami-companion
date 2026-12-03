from __future__ import annotations

from datetime import datetime, timedelta, timezone
import json
from sqlalchemy import select

from backend.adapters import dws_poller
from backend.config import settings
from backend.mcp_server import handle_jsonrpc_message
from backend.models import (
    Assignment,
    AssignmentRevision,
    DingTalkClassGroup,
    DingTalkImport,
    Family,
    Reminder,
    Student,
)
from backend.services.task_ingestion import (
    compute_local_due_at,
    revise_same_day_assignment,
    upsert_learning_task,
)


def _create_family_and_student(db_session, fid: str, sid: str):
    fam = Family(id=fid, name="测试家庭", timezone="Asia/Shanghai")
    stu = Student(
        id=sid,
        family_id=fid,
        name="元宝",
        grade=4,
        textbook_version="人教版",
        graphiti_group_id=f"grp_{sid}",
    )
    db_session.add_all([fam, stu])
    db_session.commit()
    return fam, stu


def test_cross_channel_same_day_dedup_and_cross_day_preservation(db_session):
    _create_family_and_student(db_session, "fam_ing_1", "stu_ing_1")
    mon_evening = datetime(2026, 11, 30, 10, 0, tzinfo=timezone.utc)  # 18:00 CST Mon
    tue_evening = datetime(2026, 12, 1, 10, 0, tzinfo=timezone.utc)   # 18:00 CST Tue

    # 1. DingTalk class group adds "数学练习册P42第1-5题"
    a1, created1 = upsert_learning_task(
        db_session,
        family_id="fam_ing_1",
        student_id="stu_ing_1",
        subject="数学",
        content="练习册P42第1-5题",
        source_conversation_id="cid_class_401",
        sender_id="teacher_wang",
        published_at=mon_evening,
    )
    assert created1 is True

    # 2. Same day, different channel (WorkBuddy MCP) adds normalized equivalent "练习册第42页 1-5题" -> deduplicated!
    a2, created2 = upsert_learning_task(
        db_session,
        family_id="fam_ing_1",
        student_id="stu_ing_1",
        subject="数学",
        content="练习册第42页 1-5题",
        source_conversation_id="workbuddy_mcp",
        sender_id="workbuddy",
        published_at=mon_evening + timedelta(minutes=20),
    )
    assert created2 is False
    assert a2.id == a1.id

    # 3. WorkBuddy MCP tool call on same day also deduplicates cleanly
    mcp_resp = handle_jsonrpc_message(
        db_session,
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tools/call",
            "params": {
                "name": "yami_add_assignment",
                "arguments": {
                    "family_id": "fam_ing_1",
                    "student_id": "stu_ing_1",
                    "subject": "数学",
                    "content": "口算一页",
                },
            },
        },
    )
    p1 = json.loads(mcp_resp["result"]["content"][0]["text"])
    assert p1["created"] is True and p1["deduplicated"] is False

    mcp_resp2 = handle_jsonrpc_message(
        db_session,
        {
            "jsonrpc": "2.0",
            "id": 2,
            "method": "tools/call",
            "params": {
                "name": "yami_add_assignment",
                "arguments": {
                    "family_id": "fam_ing_1",
                    "student_id": "stu_ing_1",
                    "subject": "数学",
                    "content": "口算一页",
                },
            },
        },
    )
    p2 = json.loads(mcp_resp2["result"]["content"][0]["text"])
    assert p2["created"] is False and p2["deduplicated"] is True

    # 4. Next study day (Tuesday), same routine task "练习册P42第1-5题" MUST NOT be swallowed
    a3, created3 = upsert_learning_task(
        db_session,
        family_id="fam_ing_1",
        student_id="stu_ing_1",
        subject="数学",
        content="练习册P42第1-5题",
        source_conversation_id="cid_class_401",
        sender_id="teacher_wang",
        published_at=tue_evening,
    )
    assert created3 is True
    assert a3.id != a1.id


def test_teacher_revise_assignment_bumps_version_and_cancels_stale_reminders(db_session):
    _create_family_and_student(db_session, "fam_rev_1", "stu_rev_1")
    pub = datetime(2026, 12, 1, 9, 30, tzinfo=timezone.utc)  # 17:30 CST

    asg, created = upsert_learning_task(
        db_session,
        family_id="fam_rev_1",
        student_id="stu_rev_1",
        subject="数学",
        content="练习册P42第1-5题",
        source_conversation_id="cid_402",
        sender_id="teacher_wang",
        published_at=pub,
    )
    assert created is True and asg.version == 1

    # Attach an active reminder to v1
    rem = Reminder(
        id="rem_rev_test",
        idempotency_key="rem_rev_test_k",
        family_id="fam_rev_1",
        student_id="stu_rev_1",
        assignment_id=asg.id,
        kind="check",
        anchor_label="数学提醒",
        scheduled_for=pub + timedelta(hours=2),
        expires_at=pub + timedelta(hours=6),
        status="candidate",
    )
    db_session.add(rem)
    db_session.commit()

    # Teacher sends correction 30 min later
    updated = revise_same_day_assignment(
        db_session,
        family_id="fam_rev_1",
        student_id="stu_rev_1",
        subject="数学",
        new_content="更正：第5题不做，只做练习册P42第1-4题",
        published_at=pub + timedelta(minutes=30),
        source_message_id="msg_corr_1",
        page_ref="P42",
        commit=True,
    )
    assert updated is not None
    assert updated.id == asg.id
    assert updated.version == 2
    assert "第1-4题" in updated.content

    revs = list(db_session.scalars(select(AssignmentRevision).where(AssignmentRevision.assignment_id == asg.id)))
    assert len(revs) == 2
    assert db_session.get(Reminder, "rem_rev_test").status == "cancelled"


def test_dws_poller_dead_letters_after_max_retries(db_session, monkeypatch):
    _create_family_and_student(db_session, "fam_dl_1", "stu_dl_1")
    monkeypatch.setattr(settings, "family_id", "fam_dl_1", raising=False)

    group = DingTalkClassGroup(
        family_id="fam_dl_1",
        student_id="stu_dl_1",
        conversation_id="cid_dl_1",
        teachers={"t_1": "数学"},
    )
    db_session.add(group)
    db_session.add(
        DingTalkImport(
            family_id="fam_dl_1",
            student_id="stu_dl_1",
            conversation_id="cid_dl_1",
            message_id="msg_bad_1",
            pending_message={
                "text": "无法解析的异常消息",
                "sender": "王老师",
                "senderId": "t_1",
                "createTime": "2026-12-01 18:00:00",
            },
        )
    )
    db_session.commit()

    call_count = 0

    def _always_fail(*args, **kwargs):
        nonlocal call_count
        call_count += 1
        return None

    monkeypatch.setattr(dws_poller, "run_dingtalk_agent_turn", _always_fail)

    # Run 4 passes: attempts 1, 2, 3 fail; attempt 3 dead-letters; pass 4 does NOT invoke LLM again!
    for _ in range(4):
        dws_poller._process_pending(db_session, "fam_dl_1", group)

    assert call_count == dws_poller.MAX_PARSE_RETRIES
    row = db_session.scalar(
        select(DingTalkImport).where(
            DingTalkImport.family_id == "fam_dl_1",
            DingTalkImport.message_id == "msg_bad_1",
        )
    )
    assert row is not None and row.pending_message is None


def test_compute_local_due_at_never_in_past_late_night(db_session):
    _create_family_and_student(db_session, "fam_tz_1", "stu_tz_1")
    # 21:45 CST = 13:45 UTC (already past 21:30 CST)
    late_night = datetime(2026, 12, 1, 13, 45, tzinfo=timezone.utc)
    due = compute_local_due_at(
        db_session,
        "fam_tz_1",
        published_at=late_night,
        submission_mode="dingtalk_online",
        content="今晚钉钉打卡朗读",
    )
    assert due > late_night
