from datetime import datetime, timedelta, timezone
from io import BytesIO

from sqlalchemy import select

from backend.adapters import dws_poller
from backend.agent import dingtalk_agent
from backend.models import Assignment, Device, Family, GrowthRecord
from backend.reminders import service as reminders


def test_guardian_switches_only_selected_device(client, db_session):
    db_session.add_all([Device(id=uid, family_id="fam_a", hardware_uid=uid, device_token=uid, active_student_id="stu_he")
                        for uid in ("unit1", "unit2")])
    db_session.commit()
    r = client.post("/v1/auth/devices/unit1/active-student", headers={"X-Family-Id": "fam_a"}, json={"student_id": "stu_le"})
    assert r.status_code == 200
    assert db_session.get(Device, "unit1").active_student_id == "stu_le"
    assert db_session.get(Device, "unit2").active_student_id == "stu_he"
    assert client.get("/v1/devices/profile-sync", params={"hardware_uid": "unit2"}, headers={"X-Device-Token": "unit1"}).status_code == 401


def test_class_import_routing_retry_and_permissions(client, db_session, monkeypatch):
    h = {"X-Family-Id": "fam_a"}
    result = client.post("/v1/guardian/family/dingtalk/dws-sync", headers=h)
    assert result.json()["status"] == "unconfigured"
    groups = [{"student_id": stu, "conversation_id": cid, "teachers": {"staff_wang": "数学"}}
              for stu, cid in (("stu_he", "room-A"), ("stu_le", "room-B"))]
    response = client.patch("/v1/guardian/family/webhook", headers=h, json={"class_groups": groups, "quiet_start":"21:30","quiet_end":"08:15"})
    assert response.status_code == 200
    assert response.json()["quiet_end"] == "08:15"
    monkeypatch.setattr(dws_poller, "fetch_dws_messages", lambda cid, limit, since=None: [
        {"messageId":"msg1", "sender":"王老师", "senderId":"staff_wang", "text":"完成数学练习" + cid, "createTime":"2026-11-25T12:00:00Z"}])
    def parse(user_text, **_):
        if "room-B" in user_text:
            return None, "offline"
        return {"actions":[{"type":"add_assignment","subject":"数学","content":"完成A组习题"}]}, "offline"
    monkeypatch.setattr(dingtalk_agent, "_call_multimodal_doubao_seed", parse)
    monkeypatch.setattr(dingtalk_agent, "_call_deepseek_text", lambda **_: (None, "offline"))
    first = dws_poller.sync_family_via_dws(db_session, family_id="fam_a")
    assert (first["status"], first["synced_count"]) == ("partial", 1)
    monkeypatch.setattr(dingtalk_agent, "_call_multimodal_doubao_seed", lambda **_: (
        {"actions":[{"type":"clear_assignments"},{"type":"add_assignment","subject":"数学","content":"完成B组习题"}]}, "offline"))
    second = dws_poller.sync_family_via_dws(db_session, family_id="fam_a")
    assert (second["status"], second["synced_count"]) == ("ok", 1)
    assert dws_poller.sync_family_via_dws(db_session, family_id="fam_a")["status"] == "no_new"
    assert {(a.student_id, a.content) for a in db_session.scalars(select(Assignment))} == {
        ("stu_he","完成A组习题"), ("stu_le","完成B组习题")}
    assert all(s["last_success_at"] for s in client.get("/v1/guardian/family/webhook",headers=h).json()["sync_sources"])


def test_work_notice_group_syncs_without_teacher_list(client, db_session, monkeypatch):
    h = {"X-Family-Id": "fam_a"}
    r = client.patch(
        "/v1/guardian/family/webhook",
        headers=h,
        json={"class_groups": [{"student_id": "stu_he", "conversation_id": "cid_work_notice", "teachers": {}}]},
    )
    assert r.status_code == 200
    monkeypatch.setattr(
        dws_poller,
        "fetch_dws_messages",
        lambda cid, limit, since=None: [
            {
                "messageId": "wn_1",
                "sender": "家校本",
                "senderId": "app_jxb",
                "text": "12月1日英语\n1.紫色作业本P29\n2.自编P28",
                "createTime": "2026-12-01T07:22:54Z",
            }
        ],
    )
    monkeypatch.setattr(
        dingtalk_agent,
        "_call_multimodal_doubao_seed",
        lambda **_: (
            {"actions": [{"type": "add_assignment", "subject": "英语", "content": "紫色作业本P29；自编P28"}]},
            "offline",
        ),
    )
    monkeypatch.setattr(dingtalk_agent, "_call_deepseek_text", lambda **_: (None, "offline"))
    res = dws_poller.sync_family_via_dws(db_session, family_id="fam_a")
    assert (res["status"], res["synced_count"], res["errors"]) == ("ok", 1, [])
    rows = list(db_session.scalars(select(Assignment).where(Assignment.student_id == "stu_he")))
    assert any(a.subject == "英语" and "紫色作业本P29" in a.content for a in rows)


def test_shared_work_notice_routes_by_class_id_and_records_attendance(client, db_session, monkeypatch):
    h = {"X-Family-Id": "fam_a"}
    r = client.patch(
        "/v1/guardian/family/webhook",
        headers=h,
        json={
            "class_groups": [
                {
                    "student_id": "stu_le",
                    "conversation_id": "cid_school",
                    "teachers": {},
                    "student_rules": {
                        "stu_he": ["866203210", "赵梓阳"],
                        "stu_le": ["999888777", "赵熠然"],
                    },
                }
            ]
        },
    )
    assert r.status_code == 200
    monkeypatch.setattr(
        dws_poller,
        "fetch_dws_messages",
        lambda cid, limit, since=None: [
            {
                "messageId": "hw_yb",
                "sender": "练习",
                "senderId": "app_hw",
                "text": (
                    "## 12月1日科学\n学具袋制作吸管琴，下节课带来。 url: dingtalk://dingtalkclient/"
                    "action/open_platform_link?mobileLink=https%3A%2F%2Fn.dingtalk.com%2Fdingding%2F"
                    "edu-class-app%2Fedu-homework%2Findex.html%23%2Fcheck%2Fcorp1%2F80452626118%2F866203210"
                ),
                "createTime": "2026-12-01 16:30:35",
            },
            {
                "messageId": "att_rr",
                "sender": "Z里接",
                "senderId": "app_att",
                "text": "赵熠然入校通知\n\n时间：2026-12-01 07:57:17\n\n地点：申花入口1\n\n考勤状态：正常[图片消息](mediaId=https://x/a.jpg)",
                "createTime": "2026-12-01 07:57:19",
            },
        ],
    )
    monkeypatch.setattr(
        dingtalk_agent,
        "_call_multimodal_doubao_seed",
        lambda **_: (
            {"actions": [{"type": "add_assignment", "subject": "科学", "content": "用学具袋制作吸管琴，下节课带来。"}]},
            "offline",
        ),
    )
    monkeypatch.setattr(dingtalk_agent, "_call_deepseek_text", lambda **_: (None, "offline"))

    res = dws_poller.sync_family_via_dws(db_session, family_id="fam_a")
    assert (res["status"], res["synced_count"], res["errors"]) == ("ok", 2, [])
    # Science homework (classId 866203210) must route to stu_he, NOT stu_le
    he_asgs = list(db_session.scalars(select(Assignment).where(Assignment.student_id == "stu_he")))
    le_asgs = list(db_session.scalars(select(Assignment).where(Assignment.student_id == "stu_le")))
    assert any(a.subject == "科学" and "吸管琴" in a.content for a in he_asgs)
    assert not any("吸管琴" in a.content or "入校通知" in a.content for a in le_asgs)
    # Attendance notice must be recorded as GrowthRecord for stu_le, without creating an Assignment
    le_att = list(
        db_session.scalars(
            select(GrowthRecord).where(
                GrowthRecord.student_id == "stu_le",
                GrowthRecord.source_kind == "dingtalk_attendance",
            )
        )
    )
    assert len(le_att) == 1 and "赵熠然入校通知" in le_att[0].title


def test_deferred_webhook_receipt_once(db_session, monkeypatch):
    family = db_session.get(Family, "fam_a")
    family.dingtalk_webhook_url = "https://example.invalid"
    now = datetime(2026, 11, 25, 8, tzinfo=timezone.utc)
    def alert(key, at):
        return reminders.dispatch_parent_dingtalk_alert(db_session, family_id="fam_a", event_key=key,
            kind="unclear_assignment", summary="请核对通知", now=at)
    assert alert("misconfigured", now).status == "invalid_webhook"
    family.dingtalk_webhook_url = "https://oapi.dingtalk.com/robot/send?access_token=" + "a" * 64
    db_session.commit()
    calls = []
    def send(*args, **kwargs):
        calls.append(1)
        return BytesIO(b'{"errcode":0}')
    monkeypatch.setattr("urllib.request.urlopen", send)
    row = alert("later", now + timedelta(hours=6))
    assert row.status == "deferred_quiet"
    reminders.deliver_deferred_notifications(db_session, now=now + timedelta(days=1))
    reminders.deliver_deferred_notifications(db_session, now=now + timedelta(days=1))
    db_session.refresh(row)
    assert row.status == "sent" and calls == [1]
