from concurrent.futures import ThreadPoolExecutor
from datetime import date, datetime, timedelta, timezone
from threading import Barrier

import pytest
from fastapi.testclient import TestClient
from sqlalchemy import select
from sqlalchemy.orm import sessionmaker

from backend.api.main import app
from backend.db import Base, get_db, make_engine
from backend.models import Assignment, Family, Student
from backend.services.assignments import resolve_assignment_local_date
from backend.services.task_ingestion import upsert_learning_task


PATH = "/v1/guardian/students/stu_he/assignments"


def test_manual_assignment_accepts_other_subject_and_reuses_assignment(client, db_session):
    payload = {"subject": "其他", "content": "带好体育跳绳", "submission_mode": "none"}
    first = client.post(PATH, json=payload)
    assert first.status_code == 200
    assignment_id = first.json()["id"]
    client.patch(f"{PATH}/{assignment_id}/complete", json={"completed": True}).raise_for_status()

    retry = client.post(PATH, json={**payload, "content": "  带好体育跳绳。  "})
    assert retry.status_code == 200
    assert retry.json()["id"] == assignment_id
    assert db_session.get(Assignment, assignment_id).completed
    assert client.post(PATH, json={**payload, "content": "   "}).status_code == 422


def test_manual_assignment_reuses_legacy_and_cross_channel_equivalents(client, db_session):
    now = datetime.now(timezone.utc)
    legacy = Assignment(
        id="asg_man_legacy",
        family_id="fam_a",
        student_id="stu_he",
        source_conversation_id="guardian_manual",
        source_message_id="manual_legacy",
        sender_id="guardian",
        subject="语文",
        content="复习第三单元",
        submission_mode="paper_next_day",
        published_at=now,
        expires_at=now + timedelta(days=7),
    )
    db_session.add(legacy)
    db_session.commit()
    imported, _ = upsert_learning_task(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        subject="数学",
        content="2026年11月30日 数学：练习册第42页 1–5题",
        source_conversation_id="workbuddy_mcp",
        sender_id="workbuddy",
        page_ref="第42页",
    )

    old = client.post(PATH, json={"subject": "语文", "content": "复习第三单元"})
    old.raise_for_status()
    assert old.json()["id"] == legacy.id
    equivalent = client.post(PATH, json={"subject": "数学", "content": "2026/11/30 练习册P42第1-5题"})
    equivalent.raise_for_status()
    assert equivalent.json()["id"] == imported.id
    assert imported.source_conversation_id == "workbuddy_mcp"
    assert len(list(db_session.scalars(select(Assignment).where(Assignment.student_id == "stu_he")))) == 2


@pytest.mark.parametrize("manual_first", [False, True])
def test_manual_assignment_preserves_teacher_source_and_revision(client, db_session, manual_first):
    message = {
        "message_id": "teacher_assignment",
        "sender_id": "teacher_math",
        "subject": "数学",
        "content": "2026年11月30日 数学：练习册第42页 1–5题",
        "page_ref": "第42页",
        "item_range": "1–5题",
        "submission_mode": "paper_next_day",
        "published_at": "2026-11-30T09:00:00+00:00",
        "due_at": "2026-12-01T00:00:00+00:00",
    }
    batch = {
        "family_id": "fam_a",
        "student_id": "stu_he",
        "conversation_id": "teacher_group",
        "authorized_teachers": {"teacher_math": "数学"},
        "watermark_at": "2026-11-30T09:00:00+00:00",
    }
    sync_path = "/v1/sync/dingtalk/ingest"
    payload = {"subject": "数学", "content": "2026/11/30 练习册P42第1-5题", "submission_mode": "none"}
    if manual_first:
        entry = client.post(PATH, json=payload).raise_for_status().json()
        client.patch(f"{PATH}/{entry['id']}/complete", json={"completed": True}).raise_for_status()

    response = client.post(sync_path, json={**batch, "messages": [message]})
    response.raise_for_status()
    assert response.json()["created"] == (0 if manual_first else 1)
    assignment = db_session.scalar(select(Assignment).where(Assignment.source_message_id == "teacher_assignment"))
    if manual_first:
        assert assignment.id == entry["id"] and assignment.completed

    manual = client.post(PATH, json=payload)
    manual.raise_for_status()
    assert manual.json()["id"] == assignment.id
    assert (assignment.source_message_id, assignment.submission_mode) == (
        "teacher_assignment", "none" if manual_first else "paper_next_day",
    )

    revision = {
        **message,
        "message_id": "teacher_revision",
        "revises_message_id": "teacher_assignment",
        "content": "2026年11月30日 数学：练习册第42页 1–3题",
        "item_range": "1–3题",
    }
    corrected = client.post(sync_path, json={**batch, "messages": [revision]})
    corrected.raise_for_status()
    assert corrected.json()["revised"] == 1
    assert assignment.version == 2
    if manual_first:
        assert assignment.completed
    retry = client.post(sync_path, json={**batch, "messages": [message, revision]}).raise_for_status().json()
    assert retry["skipped_duplicate"] == 2


def test_shared_assignment_ingest_keeps_different_questions_and_study_dates(db_session):
    def add(content, *, student_id="stu_he", page_ref=None):
        return upsert_learning_task(
            db_session,
            family_id="fam_a",
            student_id=student_id,
            subject="数学",
            content=content,
            source_conversation_id="workbuddy_mcp",
            sender_id="workbuddy",
            page_ref=page_ref,
            published_at=datetime(2026, 12, 2, 10, tzinfo=timezone.utc),
        )

    tasks = [
        add("11月30日 练习册P42第1-23题"),
        add("11月30日 练习册P42第12-3题"),
        add("11月30日 练习册P42第1-24题"),
        add("11月30日 练习册P42第1-23题", page_ref="P43"),
        add("12月1日 练习册P42第1-23题"),
        add("11月30日 练习册P42第1-23题", student_id="stu_le"),
        add("11月30日 先做P42，再复习"),
        add("11月30日 先做，再复习P42"),
    ]
    assert all(created for _, created in tasks)
    assert len({assignment.id for assignment, _ in tasks}) == len(tasks)


def test_study_date_distinguishes_question_ranges_from_calendar_labels():
    published_at = datetime(2026, 12, 2, 10, tzinfo=timezone.utc)
    assert resolve_assignment_local_date(published_at, "1-2题写在练习本上") == date(2026, 12, 2)
    assert resolve_assignment_local_date(published_at, "1-2 题写在练习本上") == date(2026, 12, 2)
    for label in ("11月30日数学", "11/30 数学", "2026/11/30 数学", "2026-11-30 数学", "【作业】2026年11月30日数学"):
        assert resolve_assignment_local_date(published_at, label) == date(2026, 11, 30)


@pytest.mark.parametrize("with_workbuddy", [False, True])
def test_simultaneous_assignment_requests_use_one_assignment(tmp_path, monkeypatch, with_workbuddy):
    from backend.config import settings

    monkeypatch.setattr(settings, "demo_mode", True)
    engine = make_engine(f"sqlite:///{tmp_path / 'manual_assignments.db'}")
    Base.metadata.create_all(engine)
    sessions = sessionmaker(bind=engine, autoflush=False, expire_on_commit=False)
    with sessions.begin() as db:
        db.add(Family(id="fam_a", name="测试家庭"))
        db.add(Student(id="stu_he", family_id="fam_a", name="元宝", graphiti_group_id="manual_fixture"))

    def get_session():
        with sessions() as db:
            yield db

    ready = Barrier(4, timeout=10)

    monkeypatch.setitem(app.dependency_overrides, get_db, get_session)
    try:
        with TestClient(app, headers={"X-Family-Id": "fam_a"}) as concurrent_client:
            def submit(index):
                ready.wait()
                if with_workbuddy and index == 0:
                    with sessions() as db:
                        assignment, _ = upsert_learning_task(
                            db,
                            family_id="fam_a",
                            student_id="stu_he",
                            subject="数学",
                            content="练习册P42第1题",
                            source_conversation_id="workbuddy_mcp",
                            sender_id="workbuddy",
                        )
                        return assignment.id
                result = concurrent_client.post(PATH, json={"subject": "数学", "content": "练习册第42页第1题"})
                result.raise_for_status()
                return result.json()["id"]

            with ThreadPoolExecutor(max_workers=4) as workers:
                assignments = list(workers.map(submit, range(4)))
        assert len(set(assignments)) == 1
        with sessions() as db:
            assert len(list(db.scalars(select(Assignment)))) == 1
    finally:
        engine.dispose()
