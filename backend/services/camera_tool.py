from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import threading
import time
from typing import Any, Callable, Literal, Optional
import uuid

from sqlalchemy import delete, select, update
from sqlalchemy.orm import Session

from backend.models import Device, Student, WorkBuddyCameraRequest
from backend.services.desk_check import queue_desk_check
from backend.services.study_calendar import as_utc

CameraPurpose = Literal["question", "submission", "desk_check", "raw"]
CAPTURE_PREVIEW_ROOT = Path(__file__).resolve().parents[2] / ".yami_run" / "camera_previews"
WORKBUDDY_CAPTURE_PREFIX = "cam_wb_"
_PREVIEW_FILENAME = re.compile(r"preview-[0-9a-f]{32}\.(?:jpg|png)")
_PREVIEW_SCOPE = re.compile(r"[0-9a-f]{64}")
PREVIEW_RETENTION = timedelta(days=7)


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
    def __init__(self, req_id: str, device: Device, student_id: str) -> None:
        self.req_id = req_id
        self.hardware_uid = device.hardware_uid
        self.student_id = student_id
        self.profile_epoch = device.profile_epoch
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

    def create_request(self, device: Device, student_id: str, purpose: str) -> tuple[_PendingCapture, bool]:
        req_id = f"cam_{uuid.uuid4().hex[:12]}"
        pending = _PendingCapture(req_id, device, student_id)
        hardware_uid = device.hardware_uid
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
        hardware_uid: str,
        student_id: str,
        profile_epoch: int,
        image_bytes: bytes,
        mime_type: str = "image/jpeg",
    ) -> Optional[str]:
        now_iso = datetime.now(timezone.utc).isoformat()
        with self._lock:
            target: Optional[_PendingCapture] = None
            if req_id:
                target = self._by_req.get(req_id)
            elif hardware_uid and self._by_hw.get(hardware_uid):
                oldest_id = self._by_hw[hardware_uid][0]
                target = self._by_req.get(oldest_id)
            if target is None or target.event.is_set():
                return None
            if (target.hardware_uid, target.student_id, target.profile_epoch) != (hardware_uid, student_id, profile_epoch):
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
    eligible = (
        select(Device)
        .where(Device.family_id == family_id, Device.revoked.is_(False))
        .order_by(Device.updated_at.desc())
        .limit(1)
    )
    active_dev_id = db.info.get("active_device_id")
    if active_dev_id:
        active_device = db.scalar(eligible.where(Device.id == active_dev_id))
        if active_device is not None:
            return active_device

    return db.scalar(eligible.where(Device.active_student_id == student_id)) or db.scalar(eligible)


def resolve_camera_device(db: Session, family_id: str, student_id: str) -> Optional[Device]:
    device = resolve_device_for_student(db, family_id, student_id)
    active_device_id = db.info.get("active_device_id")
    if device is None or (active_device_id and device.id != active_device_id):
        return None
    if device.active_student_id is not None:
        return device if device.active_student_id == student_id else None

    student_ids = db.scalars(select(Student.id).where(Student.family_id == family_id).limit(2)).all()
    return device if student_ids == [student_id] else None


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
    dev = resolve_camera_device(db, family_id, student_id)
    if dev is None:
        return CameraCaptureResult(
            ok=False, req_id="", hardware_uid="", purpose=purpose, error="no_bound_device"
        )

    pending, pushed_ws = camera_broker.create_request(dev, student_id, purpose)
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


def _lock_camera_consent(db: Session, family_id: str, student_id: str) -> bool:
    locked = db.execute(
        update(Student)
        .where(Student.id == student_id, Student.family_id == family_id, Student.camera_consent.is_(True))
        .values(camera_consent=True)
    )
    return bool(locked.rowcount)


def capture_workbuddy_photo(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    purpose: CameraPurpose,
    timeout_seconds: float,
) -> CameraCaptureResult:
    """Wait for an authenticated device upload that may arrive in another process."""
    if not _lock_camera_consent(db, family_id, student_id):
        db.rollback()
        return CameraCaptureResult(False, "", "", purpose, error="camera_consent_required")
    device = resolve_camera_device(db, family_id, student_id)
    if device is None or not device.device_token:
        db.rollback()
        return CameraCaptureResult(False, "", "", purpose, error="no_bound_device")

    timeout = min(60.0, max(0.1, timeout_seconds))
    now = datetime.now(timezone.utc)
    req_id = f"{WORKBUDDY_CAPTURE_PREFIX}{uuid.uuid4().hex}"
    hardware_uid = device.hardware_uid
    db.add(WorkBuddyCameraRequest(
        id=req_id, family_id=family_id, student_id=student_id, device_id=device.id,
        profile_epoch=device.profile_epoch, expires_at=now + timedelta(seconds=timeout),
    ))
    db.commit()

    deadline = time.monotonic() + timeout
    try:
        while time.monotonic() < deadline:
            capture = db.execute(select(
                WorkBuddyCameraRequest.image_bytes, WorkBuddyCameraRequest.mime_type, WorkBuddyCameraRequest.captured_at,
            ).where(WorkBuddyCameraRequest.id == req_id)).one_or_none()
            if capture is None:
                return CameraCaptureResult(False, req_id, hardware_uid, purpose, error="capture_cancelled")
            if capture.image_bytes is not None:
                return CameraCaptureResult(
                    True, req_id, hardware_uid, purpose, capture.image_bytes, capture.mime_type,
                    as_utc(capture.captured_at).isoformat(),
                )
            db.rollback()
            time.sleep(min(0.1, max(0.0, deadline - time.monotonic())))
        return CameraCaptureResult(False, req_id, hardware_uid, purpose, error="capture_timeout")
    finally:
        db.execute(delete(WorkBuddyCameraRequest).where(WorkBuddyCameraRequest.id == req_id))
        db.commit()


def pending_workbuddy_capture(db: Session, *, device: Device, student_id: str) -> str:
    if not device.device_token:
        return ""
    return db.scalar(
        select(WorkBuddyCameraRequest.id)
        .join(Student, Student.id == WorkBuddyCameraRequest.student_id)
        .where(
            WorkBuddyCameraRequest.device_id == device.id,
            WorkBuddyCameraRequest.family_id == device.family_id,
            WorkBuddyCameraRequest.student_id == student_id,
            WorkBuddyCameraRequest.profile_epoch == device.profile_epoch,
            WorkBuddyCameraRequest.image_bytes.is_(None),
            WorkBuddyCameraRequest.expires_at > datetime.now(timezone.utc),
            Student.camera_consent.is_(True),
        )
        .order_by(WorkBuddyCameraRequest.created_at).limit(1)
    ) or ""


def complete_workbuddy_capture(
    db: Session,
    *,
    req_id: str,
    device: Device,
    student_id: str,
    image_bytes: bytes,
    mime_type: str,
) -> bool:
    family_id, device_id, profile_epoch, device_token = device.family_id, device.id, device.profile_epoch, device.device_token
    if not family_id or not device_token or not _lock_camera_consent(db, family_id, student_id):
        db.rollback()
        return False

    # Keep the device profile stable while verifying its request and recording the image.
    current_device = db.scalar(select(Device.id).where(
        Device.id == device_id, Device.family_id == family_id, Device.device_token == device_token,
        Device.profile_epoch == profile_epoch, Device.revoked.is_(False),
    ).with_for_update())
    if current_device is None:
        db.rollback()
        return False

    now = datetime.now(timezone.utc)
    uploaded = db.execute(update(WorkBuddyCameraRequest).where(
        WorkBuddyCameraRequest.id == req_id,
        WorkBuddyCameraRequest.device_id == device_id,
        WorkBuddyCameraRequest.family_id == family_id,
        WorkBuddyCameraRequest.student_id == student_id,
        WorkBuddyCameraRequest.profile_epoch == profile_epoch,
        WorkBuddyCameraRequest.expires_at > now,
        WorkBuddyCameraRequest.image_bytes.is_(None),
    ).values(image_bytes=image_bytes, mime_type=mime_type, captured_at=now))
    db.commit()
    return bool(uploaded.rowcount)


def _preview_directory(family_id: str, student_id: str) -> Path:
    scope_key = sha256(json.dumps([family_id, student_id]).encode()).hexdigest()
    directory = CAPTURE_PREVIEW_ROOT / scope_key
    if directory.resolve() != directory:
        raise OSError("invalid_camera_preview_directory")
    return directory


def save_temp_capture_file(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    image_bytes: bytes,
    mime_type: str,
) -> Optional[Path]:
    """Create a local WorkBuddy preview while holding the consent row against revocation."""
    if not _lock_camera_consent(db, family_id, student_id):
        db.rollback()
        return None

    ext = ".png" if "png" in (mime_type or "").lower() else ".jpg"
    out_path = None
    try:
        directory = _preview_directory(family_id, student_id)
        CAPTURE_PREVIEW_ROOT.mkdir(parents=True, mode=0o700, exist_ok=True)
        directory.mkdir(parents=True, mode=0o700, exist_ok=True)
        path = directory / f"preview-{uuid.uuid4().hex}{ext}"
        fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY | getattr(os, "O_BINARY", 0), 0o600)
        out_path = path
        with os.fdopen(fd, "wb") as photo:
            photo.write(image_bytes)
        db.commit()
    except Exception:
        try:
            if out_path is not None:
                out_path.unlink(missing_ok=True)
        finally:
            db.rollback()
        raise
    return out_path


def _purge_preview_directory(directory: Path, *, cutoff: Optional[float] = None) -> int:
    if not directory.exists():
        return 0
    count = 0
    for path in directory.iterdir():
        if not _PREVIEW_FILENAME.fullmatch(path.name) or path.is_symlink() or not path.is_file():
            continue
        try:
            if cutoff is not None and path.stat().st_mtime > cutoff:
                continue
            path.unlink()
            count += 1
        except FileNotFoundError:
            continue
    return count


def purge_capture_previews(*, family_id: str, student_id: str) -> int:
    """Erase only previews created in this student's application-owned directory."""
    return _purge_preview_directory(_preview_directory(family_id, student_id))


def purge_expired_capture_previews(*, now: datetime) -> int:
    root = CAPTURE_PREVIEW_ROOT
    if root.resolve() != root or not root.is_dir():
        return 0
    cutoff = (as_utc(now) - PREVIEW_RETENTION).timestamp()
    return sum(
        _purge_preview_directory(directory, cutoff=cutoff)
        for directory in root.iterdir()
        if _PREVIEW_SCOPE.fullmatch(directory.name) and not directory.is_symlink() and directory.is_dir()
    )
