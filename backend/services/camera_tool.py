from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
import threading
from typing import Any, Callable, Literal, Optional
import uuid

from sqlalchemy import select
from sqlalchemy.orm import Session

from backend.models import Device, Student
from backend.services.desk_check import queue_desk_check

CameraPurpose = Literal["question", "submission", "desk_check", "raw"]


@dataclass
class CameraCaptureResult:
    ok: bool
    req_id: str
    hardware_uid: str
    purpose: str
    image_bytes: bytes = b""
    mime_type: str = "image/jpeg"
    captured_at: str = ""
    error: str = ""


class _PendingCapture:
    def __init__(self, req_id: str, hardware_uid: str, purpose: str) -> None:
        self.req_id = req_id
        self.hardware_uid = hardware_uid
        self.purpose = purpose
        self.event = threading.Event()
        self.image_bytes: bytes = b""
        self.mime_type: str = "image/jpeg"
        self.captured_at: str = ""


class CameraCaptureBroker:
    """Thread-safe in-process broker bridging remote/voice capture requests with Mosaico uploads."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._by_req: dict[str, _PendingCapture] = {}
        self._by_hw: dict[str, list[str]] = {}
        self._ws_pushers: dict[str, Callable[[dict[str, Any]], bool]] = {}

    def register_ws_pusher(self, hardware_uid: str, pusher: Callable[[dict[str, Any]], bool]) -> None:
        with self._lock:
            self._ws_pushers[hardware_uid] = pusher

    def unregister_ws_pusher(self, hardware_uid: str, pusher: Callable[[dict[str, Any]], bool]) -> None:
        with self._lock:
            if self._ws_pushers.get(hardware_uid) is pusher:
                self._ws_pushers.pop(hardware_uid, None)

    def push_device_command(self, hardware_uid: str, payload: dict[str, Any]) -> bool:
        with self._lock:
            pusher = self._ws_pushers.get(hardware_uid)
        if pusher is None:
            return False
        try:
            return bool(pusher(payload))
        except Exception:
            return False

    def create_request(self, hardware_uid: str, purpose: str) -> tuple[_PendingCapture, bool]:
        req_id = f"cam_{uuid.uuid4().hex[:12]}"
        pending = _PendingCapture(req_id=req_id, hardware_uid=hardware_uid, purpose=purpose)
        with self._lock:
            self._by_req[req_id] = pending
            self._by_hw.setdefault(hardware_uid, []).append(req_id)
            pusher = self._ws_pushers.get(hardware_uid)

        pushed_ws = False
        if pusher is not None:
            try:
                pushed_ws = bool(pusher({"type": "capture_photo", "req_id": req_id, "purpose": purpose}))
            except Exception:
                pushed_ws = False
        return pending, pushed_ws

    def complete_request(
        self,
        *,
        req_id: Optional[str] = None,
        hardware_uid: Optional[str] = None,
        image_bytes: bytes,
        mime_type: str = "image/jpeg",
    ) -> Optional[str]:
        now_iso = datetime.now(timezone.utc).isoformat()
        with self._lock:
            target: Optional[_PendingCapture] = None
            if req_id and req_id in self._by_req:
                target = self._by_req[req_id]
            elif hardware_uid and self._by_hw.get(hardware_uid):
                oldest_id = self._by_hw[hardware_uid][0]
                target = self._by_req.get(oldest_id)
            if target is None:
                return None
            target.image_bytes = image_bytes
            target.mime_type = mime_type
            target.captured_at = now_iso
            target.event.set()
            return target.req_id

    def cleanup(self, req_id: str, hardware_uid: str) -> None:
        with self._lock:
            self._by_req.pop(req_id, None)
            ids = self._by_hw.get(hardware_uid)
            if ids and req_id in ids:
                ids.remove(req_id)
                if not ids:
                    self._by_hw.pop(hardware_uid, None)


camera_broker = CameraCaptureBroker()


def resolve_device_for_student(db: Session, family_id: str, student_id: str) -> Optional[Device]:
    active_dev_id = db.info.get("active_device_id")
    if active_dev_id:
        dev = db.get(Device, active_dev_id)
        if dev is not None and dev.family_id == family_id and not dev.revoked:
            return dev
    dev = db.scalar(
        select(Device)
        .where(
            Device.family_id == family_id,
            Device.revoked.is_(False),
            Device.active_student_id == student_id,
        )
        .order_by(Device.updated_at.desc())
    )
    if dev is not None:
        return dev
    return db.scalar(
        select(Device)
        .where(Device.family_id == family_id, Device.revoked.is_(False))
        .order_by(Device.updated_at.desc())
    )


def capture_device_photo(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    purpose: CameraPurpose = "desk_check",
    timeout_seconds: float = 10.0,
) -> CameraCaptureResult:
    """Unified foundational Camera Tool: consent-gated on-demand V4L2 capture from Mosaico.

    Triggers capture immediately over active WebSocket when connected, and also increments
    `device.desk_check_seq` so devices polling `profile-sync` capture and upload seamlessly.
    """
    stu = db.get(Student, student_id)
    if stu is None or stu.family_id != family_id:
        return CameraCaptureResult(
            ok=False, req_id="", hardware_uid="", purpose=purpose, error="student_not_found"
        )
    if not stu.camera_consent:
        return CameraCaptureResult(
            ok=False, req_id="", hardware_uid="", purpose=purpose, error="camera_consent_required"
        )
    dev = resolve_device_for_student(db, family_id, student_id)
    if dev is None:
        return CameraCaptureResult(
            ok=False, req_id="", hardware_uid="", purpose=purpose, error="no_bound_device"
        )

    pending, pushed_ws = camera_broker.create_request(dev.hardware_uid, purpose)
    if not pushed_ws:
        # Fallback for devices not currently holding an open voice WS: trigger via profile-sync `dchk`
        queue_desk_check(db, dev.hardware_uid)

    try:
        arrived = pending.event.wait(timeout=max(0.1, float(timeout_seconds)))
        if arrived and pending.image_bytes:
            return CameraCaptureResult(
                ok=True,
                req_id=pending.req_id,
                hardware_uid=dev.hardware_uid,
                purpose=purpose,
                image_bytes=pending.image_bytes,
                mime_type=pending.mime_type,
                captured_at=pending.captured_at,
            )
        return CameraCaptureResult(
            ok=False,
            req_id=pending.req_id,
            hardware_uid=dev.hardware_uid,
            purpose=purpose,
            error="capture_timeout",
        )
    finally:
        camera_broker.cleanup(pending.req_id, dev.hardware_uid)


def save_temp_capture_file(req_id: str, image_bytes: bytes, mime_type: str = "image/jpeg") -> Path:
    """Persist a temporary capture under `.yami_run/camera_tmp/` for local WorkBuddy inspection."""
    root = Path(__file__).resolve().parents[2] / ".yami_run" / "camera_tmp"
    root.mkdir(parents=True, exist_ok=True)
    ext = ".png" if "png" in (mime_type or "").lower() else ".jpg"
    safe_id = "".join(ch for ch in (req_id or "photo") if ch.isalnum() or ch in ("_", "-")) or "photo"
    out_path = root / f"{safe_id}{ext}"
    out_path.write_bytes(image_bytes)
    return out_path
