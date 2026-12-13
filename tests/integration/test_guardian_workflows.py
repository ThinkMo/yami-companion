from sqlalchemy import select

from backend.config import settings
from backend.models import DictationSession, ReviewItem


def register(client, account):
    result = client.post("/v1/auth/register", json={"account": account, "password": "testing-only"})
    assert result.status_code == 200
    data = result.json()
    return {"Authorization": "Bearer " + data["access_token"]}, data["default_student"]["id"]


def test_production_roster_consent_and_logout(client, monkeypatch):
    monkeypatch.setattr(settings, "demo_mode", False, raising=False)
    assert client.get("/v1/guardian/students", headers={"X-Family-Id": "fam_a"}).status_code == 401
    assert client.post("/v1/guardian/dev/seed-demo").status_code == 404
    auth, first = register(client, "guardian_one")
    new = client.post("/v1/guardian/students", headers=auth, json={"name": "二宝", "grade": 2})
    assert new.status_code == 200
    rows = client.get("/v1/guardian/students", headers=auth).json()
    assert {r["student_id"] for r in rows} == {first, new.json()["student_id"]}
    assert all(not r["voiceprint_consent"] and not r["camera_consent"] for r in rows)
    assert client.post("/v1/auth/logout", headers=auth).status_code == 200
    assert client.get("/v1/guardian/students", headers=auth).status_code == 401


def test_parent_dictation_finishes_only_after_self_check(client, db_session):
    auth, sid = register(client, "word_parent")
    other, _ = register(client, "other_parent")
    path = "/v1/guardian/dictation"
    payload = {"student_id": sid, "title": "练习", "subject": "语文", "words": [["春天", ""]]}
    old = client.post(path, headers=auth, json=payload).json()["session_id"]
    new = client.post(path, headers=auth, json=payload).json()["session_id"]
    assert db_session.get(DictationSession, old).status == "replaced"
    check = f"{path}/{new}/self-check"
    step = f"{path}/{new}/step"
    assert client.post(step, headers=other, json={"action": "next"}).status_code == 404
    assert client.post(check, headers=other, json={"missed_words": []}).status_code == 404
    assert client.post(step, headers=auth, json={"action": "skip"}).json()["status"] == "self_check"
    listing = client.get(f"/v1/guardian/students/{sid}/dictations", headers=auth).json()
    assert listing[0]["words"][0] == {"word": "春天", "skipped": True}
    for _ in range(2):
        assert client.post(check, headers=auth, json={"missed_words": ["春天"]}).status_code == 200
    assert len(list(db_session.scalars(select(ReviewItem).where(ReviewItem.student_id == sid)))) == 1


def test_paused_dictation_has_no_new_session(client):
    auth, sid = register(client, "paused_parent")
    client.patch(f"/v1/guardian/students/{sid}/skills/voice-dictation", headers=auth, json={"enabled": False})
    result = client.post("/v1/guardian/dictation/natural", headers=auth, json={"student_id": sid, "utterance": "听写第3单元第4课组词"})
    assert result.status_code == 403


def test_exact_breed_and_rename_preserve_pet_state(client, db_session):
    auth, sid = register(client, "pet_parent")
    path = f"/v1/guardian/students/{sid}/pet"
    result = client.patch(path, headers=auth, json={"breed": "aurora_dragon"})
    assert result.json()["pet"]["breed"] == "aurora_dragon"
    from backend.models import PetProfile
    pet = db_session.get(PetProfile, sid)
    pet.is_runaway = True
    pet.hunger = 0
    db_session.commit()
    saved = client.patch(path, headers=auth, json={"breed": "aurora_dragon", "pet_name": "星星"}).json()["pet"]
    assert saved["pet_name"] == "星星" and saved["is_runaway"] and saved["hunger"] == 0


def test_device_receipt_distinguishes_queued_displayed_and_spoken(client):
    auth, student_id = register(client, "device_parent")
    base = f"/v1/guardian/students/{student_id}"
    data = client.post("/v1/guardian/dictation/natural", headers=auth,
                       json={"student_id": student_id, "utterance": "听写：春天、夏天"}).json()
    session_id = data["session_id"]
    queued = client.get(base + "/dictations", headers=auth).json()[0]
    assert queued["device_online"] is False and queued["delivered_at"] is None
    uid = "receipt-fixture"
    code = client.post("/v1/pairing/issue", json={"hardware_uid": uid}).json()["pairing_code"]
    client.post("/v1/auth/devices/claim", headers=auth, json={"pairing_code": code}).raise_for_status()
    token = client.get("/v1/pairing/poll", params={"hardware_uid": uid, "code": code}).json()["device_token"]
    device = {"X-Device-Token": token}
    profile = client.get("/v1/devices/profile-sync", headers=device).json()
    assert profile["dictation_id"] == session_id and "听写" in profile["t0"]
    client.post(f"/v1/devices/dictations/{session_id}/receipt", headers=device).raise_for_status()
    displayed = client.get(base + "/dictations", headers=auth).json()[0]
    assert displayed["device_online"] and displayed["delivered_at"] and not displayed["received_at"]
    selection = client.post("/v1/devices/select-student", headers=device,
                            json={"student_id": student_id, "method": "manual"}).json()
    client.post("/v1/voice/query", headers=device, json={
        "session_id": selection["session_id"], "profile_epoch": selection["profile_epoch"], "utterance": "开始听写",
    }).raise_for_status()
    started = client.get(base + "/dictations", headers=auth).json()[0]
    assert started["session_id"] == session_id and started["received_at"]


def test_photo_proof_stays_private_and_disappears_on_revoke(client, monkeypatch):
    import base64

    monkeypatch.setattr("backend.api.main._synthesize_macos_chinese_tts_pcm", lambda _: None)
    guardian, sid = register(client, "photo_parent")
    other, _ = register(client, "photo_other")
    base = f"/v1/guardian/students/{sid}"
    client.patch(base + "/settings", headers=guardian, json={"camera_consent": True}).raise_for_status()
    assignment_id = client.post(base + "/assignments", headers=guardian,
                                json={"subject": "数学", "content": "练习册第二页"}).json()["id"]
    uid = "photo-fixture"
    code = client.post("/v1/pairing/issue", json={"hardware_uid": uid, "has_camera": True}).json()["pairing_code"]
    client.post("/v1/auth/devices/claim", headers=guardian, json={"pairing_code": code}).raise_for_status()
    token = client.get("/v1/pairing/poll", params={"hardware_uid": uid, "code": code}).json()["device_token"]
    profile = client.get("/v1/devices/profile-sync", headers={"X-Device-Token": token}).json()
    assert profile["aid0"] == assignment_id
    image = base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aB9sAAAAASUVORK5CYII=")
    image_headers = {"X-Device-Token": token, "Content-Type": "image/png"}
    upload = client.post("/v1/vision/capture-turn", headers=image_headers, content=image,
                         params={"purpose": "submission", "assignment_id": assignment_id})
    assert upload.status_code == 200
    photo = f"{base}/assignments/{assignment_id}/photo"
    response = client.get(photo, headers=guardian)
    assert response.status_code == 200 and response.content == image
    assert "no-store" in response.headers["Cache-Control"]
    assert client.get(photo, headers=other).status_code == 404
    assert client.patch(base + "/settings", headers=guardian,
                        json={"camera_consent": False}).json()["purged_photos"] == 1
    assert client.get(photo, headers=guardian).status_code == 404


def test_retention_preserves_daily_completion_and_repeat_does_not_duplicate(client, db_session):
    from datetime import datetime, timedelta, timezone

    from backend.memory.service import run_retention_cleanup
    from backend.models import Assignment
    from backend.services.study_calendar import family_zone, local_day

    guardian, sid = register(client, "calendar_parent")
    base = f"/v1/guardian/students/{sid}"
    assignment_id = client.post(base + "/assignments", headers=guardian,
                                json={"subject": "数学", "content": "练习册第二页"}).json()["id"]
    completion = f"{base}/assignments/{assignment_id}/complete"
    client.patch(completion, headers=guardian, json={"completed": True}).raise_for_status()
    coin_path = base + "/pet"
    balance = client.get(coin_path, headers=guardian).json()["pet"]["coins"]
    for completed in (False, True, True):
        client.patch(completion, headers=guardian, json={"completed": completed}).raise_for_status()
    assert client.get(coin_path, headers=guardian).json()["pet"]["coins"] == balance
    assignment = db_session.get(Assignment, assignment_id)
    date = local_day(assignment.published_at, family_zone(db_session, assignment.family_id))
    path = base + "/growth/analytics?month=" + date.strftime("%Y-%m")
    before = client.get(path, headers=guardian).json()["monthly_calendar"]["days"][date.day - 1]
    assert (before["homework_total"], before["homework_done"]) == (1, 1)
    later = datetime.now(timezone.utc) + timedelta(days=8)
    assert run_retention_cleanup(db_session, now=later)["expired_assignments"] == 1
    assert run_retention_cleanup(db_session, now=later)["expired_assignments"] == 0
    assert client.get(path, headers=guardian).json()["monthly_calendar"]["days"][date.day - 1] == before


def test_bound_device_requires_revoke_before_new_pairing(client):
    guardian, _ = register(client, "hardware_owner")
    payload = {"hardware_uid": "registered-device"}
    code = client.post("/v1/pairing/issue", json=payload).json()["pairing_code"]
    bound = client.post("/v1/auth/devices/claim", headers=guardian, json={"pairing_code": code}).json()
    assert client.post("/v1/pairing/issue", json=payload).status_code == 409
    client.post(f"/v1/auth/devices/{bound['device_id']}/revoke", headers=guardian).raise_for_status()
    assert client.post("/v1/pairing/issue", json=payload).status_code == 200


def test_phase1_p0_tool_calls_review_queue_and_bounds(client, db_session):
    from datetime import datetime, timezone
    from backend.agent.harness import YamiAgentHarness
    from backend.models import ReviewItem

    guardian, student_id = register(client, "phase1_owner")
    me = client.get("/v1/auth/me", headers=guardian).json()
    family_id = me["family"]["id"]

    # Enable camera consent & bind a device
    from backend.models import Student

    stu = db_session.get(Student, student_id)
    stu.camera_consent = True
    db_session.commit()
    code = client.post("/v1/pairing/issue", json={"hardware_uid": "mosaico-p1-desk"}).json()["pairing_code"]
    client.post("/v1/auth/devices/claim", headers=guardian, json={"pairing_code": code}).raise_for_status()

    # 1. check_student_at_desk passes db & resolves bound device without crashing
    harness = YamiAgentHarness()
    desk_res = harness._execute_tool(
        db_session,
        family_id=family_id,
        student_id=student_id,
        name="check_student_at_desk",
        arguments={},
    )
    assert desk_res["allowed"] is True
    assert desk_res["queued_seq"] >= 1

    # 2. get_review_queue returns default status="scheduled" ReviewItem
    db_session.add(
        ReviewItem(
            id="rev_phase1_test",
            family_id=family_id,
            student_id=student_id,
            topic_id="dictation_word",
            problem_id="apple",
            method_note="默写错词巩固",
            due_at=datetime.now(timezone.utc),
        )
    )
    db_session.commit()
    rev_res = harness._execute_tool(
        db_session,
        family_id=family_id,
        student_id=student_id,
        name="get_review_queue",
        arguments={},
    )
    assert rev_res["count"] == 1
    assert rev_res["items"][0]["problem_id"] == "apple"

    # 3. Oversized audio upload is rejected with 413 instead of buffering unbounded bytes
    oversized = client.post(
        "/v1/voice/audio-turn",
        content=b"\x00" * (2 * 1024 * 1024 + 16),
        headers={"Content-Type": "audio/pcm"},
    )
    assert oversized.status_code == 413

    # 4. Logout succeeds cleanly
    assert client.post("/v1/auth/logout", headers=guardian).status_code == 200


def test_desk_check_rejects_unknown_device_and_sqlite_pragmas(db_session, tmp_path):
    import pytest
    from sqlalchemy import select, text
    from backend.agent.harness import YamiAgentHarness
    from backend.db import make_engine
    from backend.models import Device, Family, Student
    from backend.services.desk_check import queue_desk_check

    # 1. queue_desk_check must not silently create a fam_a device for an unknown UID
    with pytest.raises(ValueError, match="device_not_found"):
        queue_desk_check(db_session, "unknown-hw-uid")
    assert db_session.scalar(select(Device).where(Device.hardware_uid == "unknown-hw-uid")) is None

    # 2. check_student_at_desk on a family with no bound device returns allowed=False without creating one
    fam_c = Family(id="fam_c_nobound", name="无设备家庭")
    stu_c = Student(
        id="stu_c_nobound",
        family_id="fam_c_nobound",
        name="安安",
        grade=4,
        graphiti_group_id="grp_c_nobound",
        camera_consent=True,
    )
    db_session.add_all([fam_c, stu_c])
    db_session.commit()

    harness = YamiAgentHarness()
    res = harness._execute_tool(
        db_session,
        family_id="fam_c_nobound",
        student_id="stu_c_nobound",
        name="check_student_at_desk",
        arguments={},
    )
    assert res["allowed"] is False
    assert res["error"] == "no_bound_device"
    assert db_session.scalar(select(Device).where(Device.family_id == "fam_c_nobound")) is None

    # 3. File-backed SQLite engine enables foreign_keys, WAL mode, and busy_timeout >= 5000
    db_file = tmp_path / "wal_check.db"
    eng = make_engine(f"sqlite:///{db_file}")
    try:
        with eng.connect() as conn:
            fk = conn.execute(text("PRAGMA foreign_keys")).scalar()
            jm = conn.execute(text("PRAGMA journal_mode")).scalar()
            bt = conn.execute(text("PRAGMA busy_timeout")).scalar()
            assert fk == 1
            assert str(jm).lower() == "wal"
            assert int(bt) >= 5000
    finally:
        eng.dispose()
