from __future__ import annotations

import re

from backend.agent import dingtalk_agent
from backend.agent.harness import YamiAgentHarness
from backend.models import Device
from backend.services.camera_tool import camera_broker


def test_guardian_shadcn_bundle_served_with_assets(client):
    r = client.get("/guardian")
    assert r.status_code == 200
    assert '<div id="root"></div>' in r.text
    assets = re.findall(r'/guardian/assets/[^"\']+', r.text)
    assert len(assets) >= 2
    for asset_path in assets:
        ar = client.get(asset_path)
        assert ar.status_code == 200 and len(ar.content) > 100


def test_device_completion_requires_selected_assignment(client):
    client.post("/v1/guardian/dev/seed-demo").raise_for_status()
    path = "/v1/guardian/students/stu_he"
    pet = client.get(f"{path}/pet").json()["pet"]
    before = client.get(f"{path}/today").json()["assignments"]
    for payload, status in (({"assignment_id": "deleted-assignment"}, 404), ({}, 422)):
        res = client.post("/v1/devices/assignments/complete", json=payload)
        assert res.status_code == status
    assert client.get(f"{path}/today").json()["assignments"] == before
    assert client.get(f"{path}/pet").json()["pet"]["coins"] == pet["coins"]


def test_profile_sync_keeps_five_pending_assignments_selectable(client):
    for i in range(5):
        client.post("/v1/guardian/students/stu_he/assignments", json={
            "subject": "数学", "content": f"练习册第 {20 + i} 页",
        }).raise_for_status()
    profile = client.get("/v1/devices/profile-sync").json()
    assert profile["cnt"] == "5"
    assert len({profile[f"aid{i}"] for i in range(5)}) == 5
    assert all(profile[f"t{i}"] for i in range(5))

    for i in range(5, 9):
        client.post("/v1/guardian/students/stu_he/assignments", json={
            "subject": "数学", "content": f"练习册第 {20 + i} 页",
        }).raise_for_status()
    first = client.get("/v1/devices/profile-sync").json()
    second = client.get("/v1/devices/profile-sync", params={"task_page": 1}).json()
    assert first["cnt"] == second["cnt"] == "9"
    assert first["task_pages"] == second["task_pages"] == "2"
    assert second["task_page"] == "1"
    assert len({first[f"aid{i}"] for i in range(7)} | {second["aid0"], second["aid1"]}) == 9
    assert second["aid2"] == ""


def test_offline_pomodoro_reports_failure(client, db_session):
    client.get("/v1/devices/profile-sync").raise_for_status()
    result = YamiAgentHarness()._execute_tool(
        db_session,
        family_id="fam_a",
        student_id="stu_he",
        name="start_assignment_pomodoro",
        arguments={"subject": "语文", "minutes": 5},
    )
    assert result["started"] is False
    assert result["pushed_to_device"] is False


def test_device_complete_assignment_no_proof_and_pomodoro_push(client, db_session, monkeypatch):
    client.post("/v1/guardian/dev/seed-demo")
    headers = {"X-Family-Id": "fam_a"}

    # Ensure there is a bound device for WS command push
    dev = db_session.query(Device).filter(Device.family_id == "fam_a").first()
    if dev is None:
        dev = Device(
            id="dev_pomo_1",
            family_id="fam_a",
            hardware_uid="mosaico-pomo-01",
            device_token="tok_pomo_01",
        )
        db_session.add(dev)
        db_session.commit()

    pushed_cmds: list[dict] = []

    def _fake_pusher(cmd: dict) -> bool:
        pushed_cmds.append(cmd)
        return True

    camera_broker.register_ws_pusher(dev.hardware_uid, _fake_pusher)
    try:
        harness = YamiAgentHarness()
        res = harness._execute_tool(
            db_session,
            family_id="fam_a",
            student_id="stu_he",
            name="start_assignment_pomodoro",
            arguments={"subject": "数学", "minutes": 20},
        )
        assert res["started"] is True
        assert res["minutes"] == 20
        assert res["pushed_to_device"] is True
        assert any(c.get("type") == "pomodoro_start" and c.get("minutes") == 20 for c in pushed_cmds)
    finally:
        camera_broker.unregister_ws_pusher(dev.hardware_uid, _fake_pusher)

    # Mosaico completes the assignment directly with no photo proof required
    today_before = client.get("/v1/guardian/students/stu_he/today", headers=headers).json()
    math_asg = next(a for a in today_before["assignments"] if a["subject"] == "数学")
    comp = client.post(
        "/v1/devices/assignments/complete",
        headers={"X-Hardware-Uid": dev.hardware_uid, "X-Device-Token": dev.device_token},
        json={"assignment_id": math_asg["id"]},
    )
    assert comp.status_code == 200
    body = comp.json()
    assert body["ok"] is True
    assert body["completed"] is True
    assert body["pet_coins_gained"] >= 0

    # DingTalk complete_assignment action also trusts child with no proof
    monkeypatch.setattr(
        dingtalk_agent,
        "_call_multimodal_doubao_seed",
        lambda **_: (
            {
                "intent": "sync_content",
                "reply_title": "语文作业已完成",
                "reply_markdown": "已为你标记语文作业完成。",
                "actions": [{"type": "complete_assignment", "subject": "语文"}],
            },
            "mock",
        ),
    )
    from backend.models import Student

    stu = db_session.get(Student, "stu_he")
    dt_res = dingtalk_agent.run_dingtalk_agent_turn(
        db_session,
        family_id="fam_a",
        student=stu,
        user_text="语文作业写完了",
    )
    assert any("已完成" in line or "未找到" in line for line in dt_res.get("executed", dt_res.get("executed_actions", [])))
