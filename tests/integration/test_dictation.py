from __future__ import annotations

from urllib.parse import unquote

from backend.learning.dictation import (
    complete_dictation_self_check,
    dictation_action,
    start_dictation_from_request,
)


def test_natural_language_curriculum_dictation_by_voice_and_dingtalk(client, db_session):
    # 1. Parent sends natural-language DingTalk request: "听写第3单元第4课组词"
    sess, intro = start_dictation_from_request(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        utterance="听写第3单元第4课组词",
        source="parent_dingtalk",
    )
    assert sess is not None
    assert "第3单元第4课组词" in sess.title
    assert "均匀" in intro

    # 2. Missing curriculum lesson returns honest fallback (never hallucinates words)
    missing_sess, missing_msg = start_dictation_from_request(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        utterance="听写第9单元第1课组词",
        source="parent_dingtalk",
    )
    assert missing_sess is None
    assert "还没找到" in missing_msg

    # 3. Pure voice-driven dictation via /v1/voice/query (no screen button taps needed!)
    code = client.post("/v1/pairing/issue", json={"hardware_uid": "mosaico-dict-voice"}).json()["pairing_code"]
    tok = client.post("/v1/pairing/claim", json={"family_id": "fam_a", "pairing_code": code}).json()["device_token"]
    sel = client.post(
        "/v1/devices/select-student",
        headers={"X-Device-Token": tok},
        json={"student_id": "stu_he", "method": "manual"},
    ).json()

    # Child says: "听写第3单元第4课组词"
    start = client.post(
        "/v1/voice/query",
        headers={"X-Device-Token": tok},
        json={"session_id": sel["session_id"], "profile_epoch": sel["profile_epoch"], "utterance": "听写第3单元第4课组词"},
    ).json()
    assert start["intent"] == "dictation_start"
    assert "均匀" in start["spoken_text"]
    assert "均匀" not in start["screen_title"]  # Screen NEVER shows characters

    # Child says: "再读一遍"
    rep = client.post(
        "/v1/voice/query",
        headers={"X-Device-Token": tok},
        json={"session_id": sel["session_id"], "profile_epoch": sel["profile_epoch"], "utterance": "再读一遍"},
    ).json()
    assert rep["intent"] == "dictation_step" and "均匀" in rep["spoken_text"]

    # Child says: "写好了" -> advances to word 2 (重叠)
    w2 = client.post(
        "/v1/voice/query",
        headers={"X-Device-Token": tok},
        json={"session_id": sel["session_id"], "profile_epoch": sel["profile_epoch"], "utterance": "写好了"},
    ).json()
    assert w2["intent"] == "dictation_step" and "重叠" in w2["spoken_text"] and "重叠" not in w2["screen_title"]

    # Child says: "跳过" -> skips word 2, advances to word 3 (空隙)
    w3 = client.post(
        "/v1/voice/query",
        headers={"X-Device-Token": tok},
        json={"session_id": sel["session_id"], "profile_epoch": sel["profile_epoch"], "utterance": "跳过"},
    ).json()
    assert w3["intent"] == "dictation_step" and "空隙" in w3["spoken_text"]

    # Complete self-check: missed + skipped words queued for next-day review
    from backend.learning.dictation import get_active_dictation
    active = get_active_dictation(db_session, student_id="stu_he")
    assert active is not None
    while active.status == "in_progress":
        dictation_action(db_session, session_id=active.id, action="next")
    done_sess, queued = complete_dictation_self_check(db_session, session_id=active.id, missed_words=["住宅"])
    assert done_sess.status == "completed"
    assert set(q.problem_id for q in queued) == {"dictation_word:重叠", "dictation_word:住宅"}


def test_guardian_natural_dictation_and_hardware_audio_turn(client):
    # Guardian Web natural-language dictation trigger
    nat = client.post(
        "/v1/guardian/dictation/natural",
        headers={"X-Family-Id": "fam_a"},
        json={"student_id": "stu_he", "utterance": "听写第3单元第4课组词"},
    )
    assert nat.status_code == 200
    body = nat.json()
    assert body["found"] is True
    assert body["word_count"] >= 4
    assert "均匀" in body["spoken_text"]

    # Hardware voice audio-turn endpoint returns 16kHz PCM + headers
    fake_pcm = b"\x00\x00" * 1600  # 100ms silence
    audio_resp = client.post(
        "/v1/voice/audio-turn",
        params={"utterance": "写好了"},
        headers={"X-Hardware-Uid": "mosaico-hw-voice-1"},
        content=fake_pcm,
    )
    assert audio_resp.status_code == 200
    assert audio_resp.headers["content-type"].startswith("audio/pcm")
    assert len(audio_resp.content) > 1000
    assert audio_resp.headers["x-yami-intent"] == "dictation_step"
    assert audio_resp.headers["x-yami-audio-in-bytes"] == str(len(fake_pcm))


def test_device_screen_and_voice_both_report_pending_dictation(client, db_session, monkeypatch):
    from backend.api import main as api_main

    monkeypatch.setattr(api_main, "_synthesize_macos_chinese_tts_pcm", lambda text: b"\x00\x00" * 1600)
    session, _ = start_dictation_from_request(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        utterance="听写第3单元第4课组词",
        source="parent_guardian",
    )
    assert session is not None
    headers = {"X-Hardware-Uid": "mosaico-dictation-count"}
    profile = client.get("/v1/devices/profile-sync", params={"hardware_uid": headers["X-Hardware-Uid"]})
    profile.raise_for_status()
    assert profile.json()["cnt"] == "1"
    assert profile.json()["t0"] == "语文 · 语音听写"
    assert profile.json()["aid0"] == ""

    question = "今天有什么作业"
    response = client.post("/v1/voice/audio-turn", params={"utterance": question}, headers=headers)
    response.raise_for_status()
    spoken = unquote(response.headers["x-yami-spoken-text"])
    assert "1项语文听写待完成" in spoken
    assert "没有同步到作业" not in spoken

    with client.websocket_connect("/v1/ws/voice", headers=headers) as ws:
        ws.send_json({"type": "end_of_turn", "utterance": question})
        assert ws.receive_json() == {"type": "transcript", "text": question}
        assert "1项语文听写待完成" in ws.receive_json()["text"]
        assert ws.receive_bytes()
        assert "1项语文听写待完成" in ws.receive_json()["spoken_text"]

    response = client.post("/v1/voice/audio-turn", params={"utterance": "语文作业是什么"}, headers=headers)
    response.raise_for_status()
    assert "1项语文听写待完成" in unquote(response.headers["x-yami-spoken-text"])

    client.patch("/v1/guardian/students/stu_he/skills/voice-dictation", json={"enabled": False}).raise_for_status()
    profile = client.get("/v1/devices/profile-sync", params={"hardware_uid": headers["X-Hardware-Uid"]})
    profile.raise_for_status()
    assert profile.json()["cnt"] == "0"
    response = client.post("/v1/voice/audio-turn", params={"utterance": question}, headers=headers)
    response.raise_for_status()
    assert "没有同步到作业" in unquote(response.headers["x-yami-spoken-text"])


def test_explicit_multiline_word_list_dictation_from_dingtalk(client):
    msg = (
        "就是听写一下词语；第 17 组：\n\n崇山峻岭\n\n盘旋\n\n扩建\n\n"
        "第 18 组：\n\n柱子\n\n栏杆"
    )
    res = client.post(
        "/v1/dingtalk/bot/callback",
        headers={"X-Family-Id": "fam_a"},
        json={"family_id": "fam_a", "student_id": "stu_he", "senderNick": "家长", "text": {"content": msg}},
    )
    assert res.status_code == 200
    body = res.json()
    assert body.get("dictation_session_id") is not None
    assert "第17、18组听写" in body["markdown"]["text"]
    assert "共 5 个词" in body["markdown"]["text"]
    assert "崇山峻岭" in body["markdown"]["text"]

    # Child voice recalls the saved custom word list using Chinese numerals ('第十七组')
    recall = client.post(
        "/v1/guardian/dictation/natural",
        headers={"X-Family-Id": "fam_a"},
        json={"student_id": "stu_he", "utterance": "开始听写第十七组"},
    )
    assert recall.status_code == 200
    rbody = recall.json()
    assert rbody["found"] is True
    assert rbody["word_count"] == 5
    assert "崇山峻岭" in rbody["spoken_text"]


def test_guardian_today_syncs_pending_dictation_and_cancel(client, db_session):
    session, _ = start_dictation_from_request(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        utterance="听写第3单元第4课组词",
        source="parent_guardian",
    )
    assert session is not None

    headers = {"X-Family-Id": "fam_a"}
    today_res = client.get("/v1/guardian/students/stu_he/today", headers=headers)
    today_res.raise_for_status()
    pd_item = today_res.json()["pending_dictation"]
    assert pd_item is not None
    assert pd_item["session_id"] == session.id
    assert pd_item["subject"] == "语文"
    assert pd_item["word_count"] == len(session.words)

    profile = client.get("/v1/devices/profile-sync", params={"hardware_uid": "mosaico-today-dict"})
    profile.raise_for_status()
    assert profile.json()["cnt"] == "1"

    other_day = client.get(
        "/v1/guardian/students/stu_he/today",
        params={"target_date": "2026-01-01"},
        headers=headers,
    )
    other_day.raise_for_status()
    assert other_day.json()["pending_dictation"] is None

    # Pausing voice-dictation skill excludes it from both Guardian /today and device profile-sync
    client.patch(
        "/v1/guardian/students/stu_he/skills/voice-dictation",
        headers=headers,
        json={"enabled": False},
    ).raise_for_status()
    assert client.get("/v1/guardian/students/stu_he/today", headers=headers).json()["pending_dictation"] is None
    assert client.get("/v1/devices/profile-sync", params={"hardware_uid": "mosaico-today-dict"}).json()["cnt"] == "0"

    # Re-enabling restores both
    client.patch(
        "/v1/guardian/students/stu_he/skills/voice-dictation",
        headers=headers,
        json={"enabled": True},
    ).raise_for_status()
    assert client.get("/v1/guardian/students/stu_he/today", headers=headers).json()["pending_dictation"]["session_id"] == session.id
    assert client.get("/v1/devices/profile-sync", params={"hardware_uid": "mosaico-today-dict"}).json()["cnt"] == "1"

    # Cross-family cancel with a real second family's JWT is rejected (404)
    reg_b = client.post(
        "/v1/auth/register",
        json={
            "account": "dict_other_fam@example.com",
            "password": "password123",
            "family_name": "邻居家",
            "display_name": "邻居家长",
            "first_student_name": "天天",
            "first_student_grade": 4,
        },
    )
    reg_b.raise_for_status()
    tok_b = reg_b.json()["access_token"]
    cross = client.delete(
        f"/v1/guardian/dictation/{session.id}",
        headers={"Authorization": f"Bearer {tok_b}"},
    )
    assert cross.status_code == 404

    # Owning family cancels -> disappears from both /today and profile-sync
    cancelled = client.delete(f"/v1/guardian/dictation/{session.id}", headers=headers)
    cancelled.raise_for_status()
    assert cancelled.json() == {"session_id": session.id, "status": "cancelled"}
    assert client.get("/v1/guardian/students/stu_he/today", headers=headers).json()["pending_dictation"] is None
    assert client.get("/v1/devices/profile-sync", params={"hardware_uid": "mosaico-today-dict"}).json()["cnt"] == "0"


def test_stale_previous_day_dictation_excluded_from_today_and_voice(client, db_session):
    from datetime import timedelta
    from backend.learning.dictation import get_active_dictation, utcnow
    from backend.services.assignments import route_voice_assignment_query

    session, _ = start_dictation_from_request(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        utterance="听写第3单元第4课组词",
        source="parent_guardian",
    )
    assert session is not None
    session.created_at = utcnow() - timedelta(days=2)
    db_session.commit()

    # Stale past-day dictation must not show in device profile-sync, Guardian today, or active voice control
    profile = client.get("/v1/devices/profile-sync", params={"hardware_uid": "mosaico-stale-dict"})
    profile.raise_for_status()
    assert profile.json()["cnt"] == "0"
    assert profile.json()["dictation_id"] == ""

    today_res = client.get("/v1/guardian/students/stu_he/today", headers={"X-Family-Id": "fam_a"})
    today_res.raise_for_status()
    assert today_res.json()["pending_dictation"] is None

    assert get_active_dictation(db_session, student_id="stu_he") is None

    _, spoken, _, _, _ = route_voice_assignment_query(
        db_session, family_id="fam_a", student_id="stu_he", utterance="今天有什么作业"
    )
    assert "听写待完成" not in spoken

    # Explicitly recalling that past-day dictation starts a fresh session for today
    fresh, intro = start_dictation_from_request(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        utterance="开始听写第3单元第4课组词",
        source="student_initiated",
    )
    assert fresh is not None and fresh.id != session.id
    assert "均匀" in intro
    assert client.get("/v1/guardian/students/stu_he/today", headers={"X-Family-Id": "fam_a"}).json()["pending_dictation"]["session_id"] == fresh.id
    assert client.get("/v1/devices/profile-sync", params={"hardware_uid": "mosaico-stale-dict"}).json()["cnt"] == "1"
