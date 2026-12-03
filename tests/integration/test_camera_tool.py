from __future__ import annotations

import base64
import json
from pathlib import Path
import threading
import time

from backend.agent.harness import YamiAgentHarness
from backend.mcp_server import handle_jsonrpc_message
from backend.models import Student
from backend.services.camera_tool import camera_broker, capture_device_photo

FAKE_JPEG = b"\xff\xd8\xff\xe0" + (b"\x00\x10JFIF" + b"\xab" * 120) + b"\xff\xd9"


def _setup_family_and_device(client, db_session, account: str, hw_uid: str, *, consent: bool = True):
    reg = client.post(
        "/v1/auth/register",
        json={"account": account, "password": "testing-only", "first_student_name": "元宝"},
    ).json()
    headers = {"Authorization": "Bearer " + reg["access_token"]}
    fid = reg["family"]["id"]
    sid = reg["default_student"]["id"]
    stu = db_session.get(Student, sid)
    stu.camera_consent = consent
    db_session.commit()

    code = client.post("/v1/pairing/issue", json={"hardware_uid": hw_uid}).json()["pairing_code"]
    claim = client.post("/v1/auth/devices/claim", headers=headers, json={"pairing_code": code}).json()
    poll = client.get(f"/v1/pairing/poll?hardware_uid={hw_uid}&code={code}").json()
    return headers, fid, sid, poll["device_token"], claim["device_id"]


def test_camera_tool_consent_gate_and_unified_upload(client, db_session):
    _, fid, sid, _, _ = _setup_family_and_device(client, db_session, "cam_noconsent", "mosaico-cam-0", consent=False)
    res = capture_device_photo(db_session, family_id=fid, student_id=sid, purpose="question", timeout_seconds=0.2)
    assert res.ok is False
    assert res.error == "camera_consent_required"

    # With consent enabled: simulate WS push -> device uploads JPEG to /v1/devices/camera/upload
    _, fid2, sid2, dev_token, _ = _setup_family_and_device(client, db_session, "cam_ok", "mosaico-cam-1", consent=True)

    pushed_cmds: list[dict] = []

    def _mock_ws_pusher(cmd: dict) -> bool:
        pushed_cmds.append(cmd)
        def _upload():
            time.sleep(0.05)
            camera_broker.complete_request(req_id=cmd["req_id"], image_bytes=FAKE_JPEG, mime_type="image/jpeg")
        threading.Thread(target=_upload, daemon=True).start()
        return True

    camera_broker.register_ws_pusher("mosaico-cam-1", _mock_ws_pusher)
    try:
        cap = capture_device_photo(db_session, family_id=fid2, student_id=sid2, purpose="question", timeout_seconds=2.0)
    finally:
        camera_broker.unregister_ws_pusher("mosaico-cam-1", _mock_ws_pusher)

    assert cap.ok is True
    assert cap.image_bytes == FAKE_JPEG
    assert len(pushed_cmds) == 1 and pushed_cmds[0]["type"] == "capture_photo"

    # Direct HTTP upload endpoint also works with device token
    up = client.post(
        "/v1/devices/camera/upload?purpose=raw",
        content=FAKE_JPEG,
        headers={"Content-Type": "image/jpeg", "X-Hardware-Uid": "mosaico-cam-1", "X-Device-Token": dev_token},
    )
    assert up.status_code == 200 and up.json()["uploaded"] is True


def test_child_voice_capture_device_photo_question_tool(client, db_session):
    _, fid, sid, _, _ = _setup_family_and_device(client, db_session, "cam_voice", "mosaico-cam-2", consent=True)

    def _mock_ws_pusher(cmd: dict) -> bool:
        def _upload():
            time.sleep(0.05)
            camera_broker.complete_request(req_id=cmd["req_id"], image_bytes=FAKE_JPEG, mime_type="image/jpeg")
        threading.Thread(target=_upload, daemon=True).start()
        return True

    camera_broker.register_ws_pusher("mosaico-cam-2", _mock_ws_pusher)
    try:
        harness = YamiAgentHarness()
        out = harness._execute_tool(
            db_session,
            family_id=fid,
            student_id=sid,
            name="capture_device_photo",
            arguments={"purpose": "question", "hint": "这道应用题不会", "timeout_seconds": 2.0},
        )
    finally:
        camera_broker.unregister_ws_pusher("mosaico-cam-2", _mock_ws_pusher)

    assert out["allowed"] is True
    assert out["captured"] is True
    assert out["hint_text"]


def test_dingtalk_parent_desk_check_returns_real_photo(client, db_session):
    headers, fid, sid, _, _ = _setup_family_and_device(client, db_session, "cam_dt", "mosaico-cam-3", consent=True)

    def _mock_ws_pusher(cmd: dict) -> bool:
        def _upload():
            time.sleep(0.05)
            camera_broker.complete_request(req_id=cmd["req_id"], image_bytes=FAKE_JPEG, mime_type="image/jpeg")
        threading.Thread(target=_upload, daemon=True).start()
        return True

    camera_broker.register_ws_pusher("mosaico-cam-3", _mock_ws_pusher)
    try:
        resp = client.post(
            "/v1/dingtalk/bot/callback",
            headers=headers,
            json={"senderNick": "妈妈", "text": {"content": "拍张照看看元宝学习状态"}, "wait_seconds": 2.0},
        )
    finally:
        camera_broker.unregister_ws_pusher("mosaico-cam-3", _mock_ws_pusher)

    assert resp.status_code == 200
    body = resp.json()
    assert body["msgtype"] == "markdown"
    assert "photo_b64" in body
    assert base64.b64decode(body["photo_b64"]) == FAKE_JPEG
    assert body["desk_check"]["student_id"] == sid


def test_workbuddy_mcp_capture_device_photo_saves_temp_image(client, db_session):
    _, fid, sid, _, _ = _setup_family_and_device(client, db_session, "cam_wb", "mosaico-cam-4", consent=True)

    def _mock_ws_pusher(cmd: dict) -> bool:
        def _upload():
            time.sleep(0.05)
            camera_broker.complete_request(req_id=cmd["req_id"], image_bytes=FAKE_JPEG, mime_type="image/jpeg")
        threading.Thread(target=_upload, daemon=True).start()
        return True

    camera_broker.register_ws_pusher("mosaico-cam-4", _mock_ws_pusher)
    try:
        mcp_resp = handle_jsonrpc_message(
            db_session,
            {
                "jsonrpc": "2.0",
                "id": 9,
                "method": "tools/call",
                "params": {
                    "name": "yami_capture_device_photo",
                    "arguments": {"family_id": fid, "student_id": sid, "purpose": "desk_check", "timeout_seconds": 2.0},
                },
            },
        )
    finally:
        camera_broker.unregister_ws_pusher("mosaico-cam-4", _mock_ws_pusher)

    assert mcp_resp["result"]["isError"] is False
    payload = json.loads(mcp_resp["result"]["content"][0]["text"])
    assert payload["captured"] is True
    img_path = Path(payload["image_path"])
    assert img_path.exists()
    assert img_path.read_bytes() == FAKE_JPEG
    img_path.unlink(missing_ok=True)
