from __future__ import annotations

import base64
from datetime import datetime, timezone
import hashlib
import hmac
import json
import secrets
import time
from typing import Any, Optional
import uuid

from fastapi import Depends, Header, HTTPException
from sqlalchemy import delete, select
from sqlalchemy.exc import IntegrityError
from sqlalchemy.orm import Session

from backend.config import settings
from backend.db import get_db
from backend.models import Family, GuardianLoginSession, GuardianUser, Student


def _b64url_encode(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).rstrip(b"=").decode("ascii")


def _b64url_decode(data: str) -> bytes:
    pad = "=" * (-len(data) % 4)
    return base64.urlsafe_b64decode(data + pad)


def hash_password(password: str) -> str:
    salt = secrets.token_hex(16)
    iters = 120_000
    dk = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt.encode("ascii"), iters)
    return f"pbkdf2_sha256${iters}${salt}${dk.hex()}"


def verify_password(password: str, stored: str) -> bool:
    try:
        algo, iters_s, salt, digest_hex = stored.split("$", 3)
        if algo != "pbkdf2_sha256":
            return False
        dk = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt.encode("ascii"), int(iters_s))
        return hmac.compare_digest(dk.hex(), digest_hex)
    except Exception:
        return False


def issue_guardian_jwt(db: Session, *, user_id: str, family_id: str, account: str, role: str = "owner") -> str:
    now = int(time.time())
    header = {"alg": "HS256", "typ": "JWT"}
    payload = {
        "sub": user_id,
        "fam": family_id,
        "acc": account,
        "role": role,
        "iat": now,
        "jti": secrets.token_urlsafe(24),
        "exp": now + settings.jwt_ttl_seconds,
    }
    h_b64 = _b64url_encode(json.dumps(header, separators=(",", ":")).encode("utf-8"))
    p_b64 = _b64url_encode(json.dumps(payload, separators=(",", ":")).encode("utf-8"))
    signing_input = f"{h_b64}.{p_b64}".encode("ascii")
    sig = hmac.new(settings.jwt_secret.encode("utf-8"), signing_input, hashlib.sha256).digest()
    token = f"{h_b64}.{p_b64}.{_b64url_encode(sig)}"
    db.execute(delete(GuardianLoginSession).where(GuardianLoginSession.expires_at <= datetime.now(timezone.utc)))
    db.add(GuardianLoginSession(
        token_digest=hashlib.sha256(token.encode()).hexdigest(),
        user_id=user_id,
        expires_at=datetime.fromtimestamp(payload["exp"], tz=timezone.utc),
    ))
    db.commit()
    return token


def verify_guardian_jwt(token: str, db: Session) -> dict[str, Any]:
    digest = hashlib.sha256(token.encode()).hexdigest()
    if db.get(GuardianLoginSession, digest) is None:
        raise ValueError("invalid_session")
    parts = token.strip().split(".")
    if len(parts) != 3:
        raise ValueError("invalid_token_format")
    h_b64, p_b64, s_b64 = parts
    signing_input = f"{h_b64}.{p_b64}".encode("ascii")
    expected = hmac.new(settings.jwt_secret.encode("utf-8"), signing_input, hashlib.sha256).digest()
    if not hmac.compare_digest(expected, _b64url_decode(s_b64)):
        raise ValueError("invalid_token_signature")
    payload = json.loads(_b64url_decode(p_b64).decode("utf-8"))
    if int(payload.get("exp", 0)) < int(time.time()):
        raise ValueError("token_expired")
    if not payload.get("fam") or not payload.get("sub"):
        raise ValueError("invalid_token_claims")
    payload["token_digest"] = digest
    return payload


def register_guardian(
    db: Session,
    *,
    account: str,
    password: str,
    family_name: str,
    display_name: str = "家长",
    first_student_name: str = "小禾",
    first_student_grade: int = 4,
) -> tuple[GuardianUser, Family, Student, str]:
    norm_acc = account.strip().lower()
    if len(norm_acc) < 3:
        raise ValueError("account_too_short")
    if len(password) < 6:
        raise ValueError("password_too_short")
    existing = db.scalar(select(GuardianUser).where(GuardianUser.account == norm_acc))
    if existing is not None:
        raise ValueError("account_already_exists")

    fam = Family(
        id=f"fam_{uuid.uuid4().hex[:10]}",
        name=family_name.strip() or f"{first_student_name}一家",
    )
    stu = Student(
        id=f"stu_{uuid.uuid4().hex[:10]}",
        family_id=fam.id,
        name=first_student_name.strip() or "小禾",
        grade=max(1, min(9, int(first_student_grade))),
        textbook_version="人教版",
        graphiti_group_id=f"grp_{uuid.uuid4().hex[:12]}",
        camera_consent=False,
        voiceprint_consent=False,
    )
    user = GuardianUser(
        id=f"usr_{uuid.uuid4().hex[:10]}",
        family_id=fam.id,
        account=norm_acc,
        display_name=display_name.strip() or "家长",
        password_hash=hash_password(password),
        role="owner",
        created_at=datetime.now(timezone.utc),
    )
    db.add_all([fam, stu, user])
    try:
        db.commit()
    except IntegrityError as exc:
        db.rollback()
        raise ValueError("account_already_exists") from exc
    db.refresh(fam)
    db.refresh(stu)
    db.refresh(user)

    token = issue_guardian_jwt(
        db, user_id=user.id,
        family_id=fam.id,
        account=user.account,
        role=user.role,
    )
    return user, fam, stu, token


def login_guardian(db: Session, *, account: str, password: str) -> tuple[GuardianUser, str]:
    norm_acc = account.strip().lower()
    user = db.scalar(select(GuardianUser).where(GuardianUser.account == norm_acc))
    if user is None or not verify_password(password, user.password_hash):
        raise ValueError("invalid_credentials")
    token = issue_guardian_jwt(
        db, user_id=user.id,
        family_id=user.family_id,
        account=user.account,
        role=user.role,
    )
    return user, token


def get_current_guardian_claims(
    authorization: Optional[str] = Header(default=None, alias="Authorization"),
    db: Session = Depends(get_db),
) -> dict[str, Any]:
    if not authorization or not authorization.lower().startswith("bearer "):
        raise HTTPException(status_code=401, detail="missing_bearer_token")
    try:
        return verify_guardian_jwt(authorization[7:].strip(), db)
    except ValueError as exc:
        raise HTTPException(status_code=401, detail=str(exc)) from exc


def get_current_family_id(
    authorization: Optional[str] = Header(default=None, alias="Authorization"),
    x_family_id: Optional[str] = Header(default=None, alias="X-Family-Id"),
    db: Session = Depends(get_db),
) -> str:
    if authorization:
        return str(get_current_guardian_claims(authorization, db)["fam"])
    if settings.demo_mode and x_family_id:
        if x_family_id != "fam_a":
            raise HTTPException(status_code=403, detail="demo_family_only")
        return "fam_a"
    raise HTTPException(status_code=401, detail="missing_auth")
