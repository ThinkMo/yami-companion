from __future__ import annotations

import base64
from datetime import datetime, timedelta, timezone
import json
import os
from pathlib import Path
import threading
import time

from sqlalchemy import select

from backend.agent.harness import YamiAgentHarness
from backend.mcp_server import handle_jsonrpc_message
from backend.memory.service import revoke_camera_consent_and_purge_photos, run_retention_cleanup
from backend.models import Device, Student
from backend.services import camera_tool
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
    _, fid2, sid2, dev_token, dev_id = _setup_family_and_device(client, db_session, "cam_ok", "mosaico-cam-1", consent=True)

    pushed_cmds: list[dict] = []

    profile_epoch = db_session.get(Device, dev_id).profile_epoch

    def _mock_ws_pusher(cmd: dict) -> bool:
        pushed_cmds.append(cmd)
        def _upload():
            time.sleep(0.05)
            camera_broker.complete_request(
                req_id=cmd["req_id"], hardware_uid="mosaico-cam-1", student_id=sid2,
                profile_epoch=profile_epoch, image_bytes=FAKE_JPEG,
            )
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


def test_camera_request_refuses_a_device_bound_to_another_student(client, db_session):
    _, fid, sid, _, dev_id = _setup_family_and_device(client, db_session, "cam_sibling", "mosaico-sibling")
    sibling = Student(id="stu_camera_sibling", family_id=fid, name="豆豆", graphiti_group_id="grp_camera_sibling")
    db_session.add(sibling)
    db_session.get(Device, dev_id).active_student_id = sibling.id
    db_session.commit()

    result = capture_device_photo(db_session, family_id=fid, student_id=sid, timeout_seconds=0.1)

    assert result.error == "no_bound_device"
    assert db_session.get(Device, dev_id).desk_check_seq == 0


def test_voice_camera_request_rejects_upload_after_device_changes_profile(client, db_session):
    uid = "mosaico-camera-profile-change"
    _, family_id, student_id, token, device_id = _setup_family_and_device(client, db_session, "cam_profile", uid)
    sibling = Student(id="stu_cam_zz_sibling", family_id=family_id, name="豆豆", graphiti_group_id="sibling_cam",
                      camera_consent=True)
    db_session.get(Device, device_id).active_student_id = student_id
    db_session.add(sibling)
    db_session.commit()
    device = {"X-Device-Token": token}
    uploads = []

    def pusher(event):
        client.post("/v1/devices/select-student", headers=device,
                    json={"student_id": sibling.id, "method": "manual"}).raise_for_status()
        upload = client.post("/v1/devices/camera/upload", params={"req_id": event["req_id"]},
                             headers={**device, "Content-Type": "image/jpeg"},
                             content=FAKE_JPEG).raise_for_status()
        uploads.append(upload.json()["matched_req_id"])
        return True

    camera_broker.register_ws_pusher(uid, pusher)
    try:
        result = capture_device_photo(db_session, family_id=family_id, student_id=student_id, timeout_seconds=0.1)
    finally:
        camera_broker.unregister_ws_pusher(uid, pusher)
    assert uploads == [None]
    assert not result.ok and result.error == "capture_timeout"


def test_child_voice_capture_device_photo_question_tool(client, db_session):
    _, fid, sid, _, dev_id = _setup_family_and_device(client, db_session, "cam_voice", "mosaico-cam-2", consent=True)

    profile_epoch = db_session.get(Device, dev_id).profile_epoch

    def _mock_ws_pusher(cmd: dict) -> bool:
        def _upload():
            time.sleep(0.05)
            camera_broker.complete_request(
                req_id=cmd["req_id"], hardware_uid="mosaico-cam-2", student_id=sid,
                profile_epoch=profile_epoch, image_bytes=FAKE_JPEG,
            )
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


def test_dingtalk_parent_desk_check_returns_real_photo(client, db_session, monkeypatch):
    monkeypatch.setattr("backend.api.main._call_doubao_vision_desk_check", lambda *_: (True, "坐在书桌旁。"))
    headers, fid, sid, _, dev_id = _setup_family_and_device(client, db_session, "cam_dt", "mosaico-cam-3", consent=True)

    profile_epoch = db_session.get(Device, dev_id).profile_epoch

    def _mock_ws_pusher(cmd: dict) -> bool:
        def _upload():
            time.sleep(0.05)
            camera_broker.complete_request(
                req_id=cmd["req_id"], hardware_uid="mosaico-cam-3", student_id=sid,
                profile_epoch=profile_epoch, image_bytes=FAKE_JPEG,
            )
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


def test_vision_desk_check_does_not_confirm_presence_without_provider(client, db_session, monkeypatch):
    from backend.config import settings

    monkeypatch.setattr(settings, "ark_api_key", "")
    monkeypatch.setattr(settings, "hunyuan_api_key", "")
    _, _, sid, token, _ = _setup_family_and_device(client, db_session, "cam_no_vision", "mosaico-cam-no-vision")

    response = client.post("/v1/vision/desk-check", content=FAKE_JPEG,
                           headers={"X-Device-Token": token, "Content-Type": "image/jpeg"})
    assert response.status_code == 503
    assert db_session.get(Student, sid).last_desk_check_at is None


def _workbuddy_capture(db_session, fid, sid, hw_uid, *, before_upload=None):
    profile_epoch = db_session.scalar(select(Device.profile_epoch).where(Device.hardware_uid == hw_uid))

    def pusher(cmd: dict) -> bool:
        if before_upload is not None:
            before_upload()
        camera_broker.complete_request(
            req_id=cmd["req_id"], hardware_uid=hw_uid, student_id=sid,
            profile_epoch=profile_epoch, image_bytes=FAKE_JPEG,
        )
        return True

    camera_broker.register_ws_pusher(hw_uid, pusher)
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
        camera_broker.unregister_ws_pusher(hw_uid, pusher)

    assert mcp_resp["result"]["isError"] is False
    return json.loads(mcp_resp["result"]["content"][0]["text"])


def test_workbuddy_preview_path_is_purged_when_camera_consent_is_revoked(client, db_session, tmp_path, monkeypatch):
    monkeypatch.setattr(camera_tool, "capture_workbuddy_photo", capture_device_photo)
    monkeypatch.setattr(camera_tool, "CAPTURE_PREVIEW_ROOT", tmp_path / ".yami_run" / "camera_previews")
    legacy_dir = tmp_path / ".yami_run" / "camera_tmp"
    legacy_dir.mkdir(parents=True)
    legacy_photo = legacy_dir / "cam_0123456789ab.jpg"
    legacy_photo.write_bytes(FAKE_JPEG)
    headers, fid, sid, _, device_id = _setup_family_and_device(client, db_session, "cam_wb", "mosaico-cam-4")
    _, other_fid, other_sid, _, _ = _setup_family_and_device(client, db_session, "cam_other", "mosaico-cam-5")
    sibling_id = "stu_preview_sibling"
    db_session.get(Device, device_id).active_student_id = sid
    db_session.add(Student(
        id=sibling_id, family_id=fid, name="果果", graphiti_group_id="grp_preview_sibling", camera_consent=True,
    ))
    db_session.add(Device(
        id="dev_camera_sibling", family_id=fid, hardware_uid="camera-preview-sibling", active_student_id=sibling_id,
    ))
    db_session.commit()

    payload = _workbuddy_capture(db_session, fid, sid, "mosaico-cam-4")
    other_payload = _workbuddy_capture(db_session, other_fid, other_sid, "mosaico-cam-5")
    sibling_payload = _workbuddy_capture(db_session, fid, sibling_id, "camera-preview-sibling")
    assert all(result["captured"] for result in (payload, other_payload, sibling_payload))
    image_path = Path(payload["image_path"])
    other_image_path = Path(other_payload["image_path"])
    sibling_path = Path(sibling_payload["image_path"])
    assert image_path.read_bytes() == FAKE_JPEG

    revoked = client.patch(f"/v1/guardian/students/{sid}/settings", headers=headers, json={"camera_consent": False})

    assert revoked.status_code == 200
    assert revoked.json()["purged_photos"] == 1
    assert not image_path.exists()
    assert other_image_path.read_bytes() == legacy_photo.read_bytes() == FAKE_JPEG
    assert sibling_path.read_bytes() == FAKE_JPEG
    assert _workbuddy_capture(db_session, fid, sid, "mosaico-cam-4")["captured"] is False


def test_workbuddy_preview_cannot_be_saved_after_consent_is_revoked_during_capture(client, db_session, tmp_path, monkeypatch):
    monkeypatch.setattr(camera_tool, "capture_workbuddy_photo", capture_device_photo)
    monkeypatch.setattr(camera_tool, "CAPTURE_PREVIEW_ROOT", tmp_path / ".yami_run" / "camera_previews")
    _, fid, sid, _, _ = _setup_family_and_device(client, db_session, "cam_race", "mosaico-cam-6")

    payload = _workbuddy_capture(
        db_session, fid, sid, "mosaico-cam-6",
        before_upload=lambda: revoke_camera_consent_and_purge_photos(db_session, family_id=fid, student_id=sid),
    )

    assert payload["captured"] is False
    assert payload["error"] == "camera_consent_required"
    assert not list(tmp_path.rglob("*.jpg"))


def test_retention_removes_expired_workbuddy_previews_only(db_session):
    def save_preview():
        return camera_tool.save_temp_capture_file(
            db_session, family_id="fam_a", student_id="stu_he", image_bytes=FAKE_JPEG, mime_type="image/jpeg",
        )

    now = datetime.now(timezone.utc)
    expired, fresh = save_preview(), save_preview()
    assert expired and fresh
    unmanaged = expired.parent / "outside-policy.jpg"
    unmanaged.write_bytes(FAKE_JPEG)
    old_timestamp = (now - timedelta(days=8)).timestamp()
    for image in (expired, unmanaged):
        os.utime(image, (old_timestamp, old_timestamp))

    assert run_retention_cleanup(db_session, now=now)["purged_photos"] == 1
    assert not expired.exists()
    assert fresh.read_bytes() == unmanaged.read_bytes() == FAKE_JPEG
