from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import time

from fastapi.testclient import TestClient
import pytest
from sqlalchemy import create_engine, select
from sqlalchemy.orm import sessionmaker

from backend.api import main as api
from backend.db import Base, get_db
from backend.memory.service import revoke_camera_consent_and_purge_photos
from backend.models import Device, Family, Student, WorkBuddyCameraRequest
from backend.services import camera_tool


@pytest.mark.parametrize("outcome", ["captured", "profile_switched", "consent_revoked"])
def test_workbuddy_stdio_capture_via_authenticated_device_api(tmp_path, monkeypatch, outcome):
    database_url = f"sqlite:///{(tmp_path / 'camera.db').as_posix()}"
    engine = create_engine(database_url)
    Base.metadata.create_all(bind=engine)
    sessions = sessionmaker(bind=engine)
    with sessions.begin() as db:
        db.add(Family(id="family-a", name="合成家庭"))
        db.add(Student(id="student-a", family_id="family-a", name="甲", graphiti_group_id="group-a", camera_consent=True))
        db.add(Student(id="student-b", family_id="family-a", name="乙", graphiti_group_id="group-b", camera_consent=True))
        db.add(Device(id="device-a", family_id="family-a", hardware_uid="camera-a", device_token="test-token-a", active_student_id="student-a"))
        db.add(Device(id="device-b", family_id="family-a", hardware_uid="camera-b", device_token="test-token-b", active_student_id="student-b"))

    def isolated_db():
        with sessions() as db:
            yield db

    monkeypatch.setitem(api.app.dependency_overrides, get_db, isolated_db)
    monkeypatch.setattr(api, "init_db", lambda: None)
    preview_dir = tmp_path / "previews"
    monkeypatch.setattr(camera_tool, "CAPTURE_PREVIEW_ROOT", preview_dir)
    entrypoint = (
        "import sys; from pathlib import Path; from backend.services import camera_tool; "
        "camera_tool.CAPTURE_PREVIEW_ROOT = Path(sys.argv[1]); "
        "from backend.mcp_server import main; main()"
    )
    rpc = {
        "jsonrpc": "2.0",
        "id": 1,
        "method": "tools/call",
        "params": {
            "name": "yami_capture_device_photo",
            "arguments": {"family_id": "family-a", "student_id": "student-a", "timeout_seconds": 3},
        },
    }
    photo = b"\xff\xd8\xff\xe0" + b"\x00\x10JFIF" + b"\x9a" * 70 + b"\xff\xd9"
    device_a = {"X-Device-Token": "test-token-a"}
    device_b = {"X-Device-Token": "test-token-b"}
    with TestClient(api.app) as client, subprocess.Popen(
        [sys.executable, "-c", entrypoint, str(preview_dir)],
        env=dict(os.environ, YAMI_DATABASE_URL=database_url),
        text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as process:
        try:
            process.stdin.write(json.dumps(rpc) + "\n")
            process.stdin.flush()
            req_id = ""
            expires = time.monotonic() + 4
            while not req_id and time.monotonic() < expires:
                profile = client.get("/v1/devices/profile-sync", headers=device_a)
                profile.raise_for_status()
                req_id = profile.json().get("camera_request_id", "")
                if not req_id:
                    time.sleep(0.05)
            assert req_id, "Target device did not see the WorkBuddy request"
            assert client.get("/v1/devices/profile-sync", headers=device_b).json()["camera_request_id"] == ""

            upload_url = f"/v1/devices/camera/upload?req_id={req_id}"
            if outcome == "captured":
                client.post("/v1/devices/active-student?slot=0", headers=device_b).raise_for_status()
                assert client.post(upload_url, headers=device_b, content=photo).status_code == 404
                accepted = client.post(upload_url, headers=device_a, content=photo)
                assert accepted.status_code == 200
                assert accepted.json()["matched_req_id"] == req_id
                assert client.post(upload_url, headers=device_a, content=photo).status_code == 404
            elif outcome == "profile_switched":
                client.post("/v1/devices/active-student?slot=1", headers=device_a).raise_for_status()
                client.post("/v1/devices/active-student?slot=0", headers=device_a).raise_for_status()
                assert client.get("/v1/devices/profile-sync", headers=device_a).json()["camera_request_id"] == ""
                assert client.post(upload_url, headers=device_a, content=photo).status_code == 404
            else:
                with sessions() as db:
                    revoke_camera_consent_and_purge_photos(db, family_id="family-a", student_id="student-a")
                assert client.get("/v1/devices/profile-sync", headers=device_a).json()["camera_request_id"] == ""
                assert client.post(upload_url, headers=device_a, content=photo).status_code == 403

            stdout, stderr = process.communicate(timeout=6)
            assert process.returncode == 0, stderr
        finally:
            if process.poll() is None:
                process.kill()

    response = json.loads(stdout)["result"]
    assert response["isError"] is False
    capture = json.loads(response["content"][0]["text"])
    assert capture["student_id"] == "student-a" and capture["req_id"] == req_id
    if outcome == "captured":
        assert capture["captured"] is True
        assert Path(capture["image_path"]).read_bytes() == photo
    else:
        assert capture["captured"] is False
        assert not list(preview_dir.rglob("*.jpg"))
    with sessions() as db:
        assert db.scalar(select(WorkBuddyCameraRequest.id)) is None
