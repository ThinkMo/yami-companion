"""Automatic DingTalk personal-account sync powered by official `dws` CLI + Doubao Seed Agent Harness.

Pulls new messages from configured DingTalk conversations (e.g. "工作通知:XX小学"
and school class groups) via `dws chat +chat-messages --conversation-id <cid>`, deduplicates
by `messageId`, and routes each new message through `run_dingtalk_agent_turn` (Doubao Seed 2.1
+ DeepSeek) to create Assignments, Parent Todos (e.g. 需签字通知), and Teacher Praise records.

Usage:
    # One-shot sync:
    .venv/bin/python -m backend.adapters.dws_poller --once

    # Continuous background polling every 120s:
    .venv/bin/python -m backend.adapters.dws_poller --interval 120
"""
from __future__ import annotations

import argparse
from datetime import datetime, timedelta, timezone
import json
import logging
from pathlib import Path
import re
import shutil
import subprocess
import time
from typing import Any
import urllib.parse
import uuid

from sqlalchemy import select, update
from sqlalchemy.exc import IntegrityError
from sqlalchemy.orm import Session

from backend.agent.dingtalk_agent import run_dingtalk_agent_turn
from backend.config import settings
from backend.db import SessionLocal
from backend.models import DingTalkClassGroup, DingTalkImport, DingTalkSyncState, Family, GrowthRecord, Student
from backend.services.study_calendar import as_utc

logging.basicConfig(level=logging.INFO, format="%(asctime)s [YAMI_DWS_SYNC] %(levelname)s %(message)s")
logger = logging.getLogger("yami.dws_poller")


def _find_dws_bin() -> str:
    found = shutil.which("dws")
    if found:
        return found
    candidate = Path.home() / ".local" / "bin" / "dws"
    if candidate.exists():
        return str(candidate)
    raise FileNotFoundError("dws binary not found in PATH or ~/.local/bin/dws")


def fetch_dws_messages(
    conversation_id: str, limit: int = 10, since: datetime | None = None,
) -> list[dict[str, Any]]:
    cmd = [_find_dws_bin(), "chat", "+chat-messages", "--group", conversation_id,
           "--limit", str(limit), "--no-reactions", "--format", "json"]
    if since is not None:
        cmd.extend(["--start", as_utc(since).isoformat(), "--order", "asc",
                    "--page-all", "--page-limit", "50", "--max-items", "2000"])
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=40)
    if proc.returncode:
        raise RuntimeError(f"DWS 读取失败（退出码 {proc.returncode}）")
    envelope = json.loads(proc.stdout)
    payload = envelope.get("data", envelope)
    if not isinstance(payload, dict) or not isinstance(payload.get("messages"), list):
        raise ValueError("DWS 消息格式无效")
    if payload.get("failedCount") or payload.get("partial") or (
        since is not None and (payload.get("complete") is False or payload.get("hasMore"))
    ):
        raise ValueError("DWS 未能完整读取本次消息")
    return payload["messages"]


def _published_at(message: dict) -> datetime | None:
    stamp = str(message.get("createTime") or "").strip()
    if not stamp:
        return None
    if stamp.isdigit():
        value = int(stamp)
        return datetime.fromtimestamp(value / 1000 if value > 10_000_000_000 else value, timezone.utc)
    parsed = datetime.fromisoformat(stamp.replace("Z", "+00:00"))
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=timezone(timedelta(hours=8)))
    return parsed.astimezone(timezone.utc)


_HOMEWORK_CLASS_ID_RE = re.compile(r"/check/[^/\s&]+/[^/\s&]+/(\d+)")
_ATTENDANCE_KEYWORDS = ("入校通知", "出校通知", "离校通知", "考勤状态")


def _extract_homework_class_id(raw_text: str) -> str:
    if not raw_text:
        return ""
    decoded = urllib.parse.unquote(urllib.parse.unquote(raw_text))
    m = _HOMEWORK_CLASS_ID_RE.search(decoded)
    return m.group(1) if m else ""


def _resolve_target_student_id(
    group: DingTalkClassGroup,
    family_student_ids: set[str],
    raw_text: str,
    body: str,
    class_id: str,
) -> str:
    rules = group.student_rules or {}
    if class_id:
        for sid, keywords in rules.items():
            if sid in family_student_ids and any(str(kw).strip() == class_id for kw in (keywords or [])):
                return sid
    haystack = f"{body}\n{raw_text}"
    for sid, keywords in rules.items():
        if sid not in family_student_ids:
            continue
        for kw in (keywords or []):
            token = str(kw).strip()
            if token and token in haystack:
                return sid
    return group.student_id


def _is_attendance_notice(sender: str, body: str) -> bool:
    if sender == "Z里接":
        return True
    return any(k in body for k in _ATTENDANCE_KEYWORDS)


def _record_attendance_notice(
    db: Session,
    *,
    family_id: str,
    student: Student,
    conversation_id: str,
    message_id: str,
    body: str,
    stamp: datetime | None,
) -> str:
    cleaned = re.sub(r"\[图片消息\]\([^)]*\)", "", body).strip()
    cleaned = re.sub(r"\n{2,}", " · ", cleaned).replace("\n", " · ").strip(" ·")
    title = (cleaned.split(" · ")[0] or "校园考勤通知")[:64]
    evidence = f"dingtalk:{conversation_id}:{message_id}"
    exists = db.scalar(
        select(GrowthRecord).where(
            GrowthRecord.family_id == family_id,
            GrowthRecord.student_id == student.id,
            GrowthRecord.evidence == evidence,
        )
    )
    if exists is None:
        db.add(
            GrowthRecord(
                id=f"att_{uuid.uuid4().hex[:10]}",
                family_id=family_id,
                student_id=student.id,
                category="attendance",
                title=title,
                content=cleaned[:400],
                evidence=evidence,
                source_kind="dingtalk_attendance",
                verified=True,
                created_at=stamp or datetime.now(timezone.utc),
            )
        )
    return f"已记录考勤：{title}"


def _stage_messages(
    db: Session,
    family_id: str,
    family_student_ids: set[str],
    group: DingTalkClassGroup,
    messages: list[dict],
):
    for message in messages:
        if message.get("conversationId") not in (None, "", group.conversation_id):
            raise ValueError("读取结果与班群不匹配")
        sender = message.get("sender") or ""
        sender_id = message.get("senderId") or ""
        if group.teachers and sender_id not in group.teachers and not (settings.demo_mode and sender in group.teachers):
            continue
        raw_text = str(message.get("text") or "")
        class_id = _extract_homework_class_id(raw_text)
        body = raw_text.split("url: dingtalk://")[0].strip()
        if not body:
            continue
        mid = str(message.get("messageId") or "").strip()
        if not mid:
            raise ValueError("消息缺少 ID")
        target_student_id = _resolve_target_student_id(group, family_student_ids, raw_text, body, class_id)
        already_imported = db.scalar(
            select(DingTalkImport.message_id).where(
                DingTalkImport.family_id == family_id,
                DingTalkImport.conversation_id == group.conversation_id,
                DingTalkImport.message_id == mid,
            )
        )
        if already_imported is not None:
            continue
        key = dict(family_id=family_id, student_id=target_student_id, conversation_id=group.conversation_id, message_id=mid)
        try:
            with db.begin_nested():
                db.add(DingTalkImport(**key, pending_message={
                    "text": body, "sender": sender, "senderId": sender_id,
                    "createTime": message.get("createTime"), "classId": class_id,
                }))
                db.flush()
        except IntegrityError:
            if db.get(DingTalkImport, key) is None:
                raise
    db.commit()


MAX_PARSE_RETRIES = 3


def _process_pending(db: Session, family_id: str, group: DingTalkClassGroup):
    pending = list(db.scalars(
        select(DingTalkImport)
        .filter_by(family_id=family_id, conversation_id=group.conversation_id)
        .where(DingTalkImport.pending_message.is_not(None))
    ))
    items, errors = [], []
    for row in pending:
        mid, message = row.message_id, row.pending_message
        if message is None:
            continue
        sender = message["sender"]
        student = db.get(Student, row.student_id)
        if student is None or student.family_id != family_id:
            continue
        row_scope = dict(family_id=family_id, student_id=row.student_id, conversation_id=group.conversation_id)
        attempts = int(message.get("_attempts") or 0)
        try:
            claimed = db.execute(update(DingTalkImport).filter_by(**row_scope, message_id=mid)
                                 .where(DingTalkImport.pending_message.is_not(None))
                                 .values(pending_message=None)).rowcount
            if not claimed:
                db.rollback()
                continue
            stamp = _published_at(message)
            if _is_attendance_notice(sender, message["text"]):
                action = _record_attendance_notice(
                    db, family_id=family_id, student=student,
                    conversation_id=group.conversation_id, message_id=mid,
                    body=message["text"], stamp=stamp,
                )
                db.commit()
                items.append({"message_id": mid, "student_id": student.id,
                              "conversation_id": group.conversation_id, "sender": sender,
                              "executed_actions": [action]})
                continue
            if group.teachers:
                subject = group.teachers.get(message.get("senderId"))
                if not subject and settings.demo_mode:
                    subject = group.teachers.get(sender)
                if not subject:
                    db.commit()
                    continue
            else:
                subject = "综合"
            result = run_dingtalk_agent_turn(
                db, family_id=family_id, student=student,
                user_text=message["text"], sender_nick=sender, teacher_subject=subject,
                message_published_at=stamp, import_only=True, commit=False,
                conversation_id=group.conversation_id,
            )
            if result is None:
                raise ValueError("消息解析失败")
            db.commit()
            if result["executed_actions"]:
                items.append({"message_id": mid, "student_id": student.id,
                              "conversation_id": group.conversation_id, "sender": sender,
                              "executed_actions": result["executed_actions"]})
        except Exception as exc:
            db.rollback()
            next_attempts = attempts + 1
            if next_attempts >= MAX_PARSE_RETRIES:
                # Dead-letter after MAX_PARSE_RETRIES to prevent infinite LLM token burn
                db.execute(
                    update(DingTalkImport)
                    .filter_by(**row_scope, message_id=mid)
                    .values(pending_message=None)
                )
                db.commit()
                logger.warning(
                    "Dead-lettered DingTalk message %s/%s after %d failed attempts: %s",
                    group.conversation_id, mid, next_attempts, exc,
                )
            else:
                updated_msg = dict(message, _attempts=next_attempts)
                db.execute(
                    update(DingTalkImport)
                    .filter_by(**row_scope, message_id=mid)
                    .values(pending_message=updated_msg)
                )
                db.commit()
                errors.append(f"{group.conversation_id} / {mid}：解析失败（第 {next_attempts}/{MAX_PARSE_RETRIES} 次），等待重试")
    return items, errors


def sync_family_via_dws(
    db: Session, *, family_id: str = "fam_a", conversation_ids: list[str] | None = None,
    limit_per_conv: int = 8,
) -> dict[str, Any]:
    fam = db.get(Family, family_id)
    if fam is None:
        raise ValueError("family_not_found")
    groups = list(db.scalars(select(DingTalkClassGroup).filter_by(family_id=family_id)))
    if conversation_ids is not None:
        groups = [group for group in groups if group.conversation_id in conversation_ids]
    errors, items = [], []
    result = {"family_id": family_id, "errors": errors, "synced_count": 0, "synced_items": items}
    if not groups:
        if fam.dingtalk_class_group_id:
            errors.append("请在设置中为旧会话选择对应孩子并保存")
        return dict(result, status="unconfigured")
    if family_id != settings.family_id:
        errors.append("当前 DWS 登录账号未绑定此家庭")
        return dict(result, status="failed")
    successful_groups = 0
    family_student_ids = set(db.scalars(select(Student.id).where(Student.family_id == family_id)))
    for group in groups:
        cid = group.conversation_id
        student = db.get(Student, group.student_id)
        scope = dict(family_id=family_id, student_id=group.student_id, conversation_id=cid)
        state = db.scalar(select(DingTalkSyncState).filter_by(**scope))
        group_errors, received = [], []
        if not student or student.family_id != family_id:
            group_errors.append(f"{cid}：请在设置中选择对应的孩子")
        else:
            try:
                messages = fetch_dws_messages(
                    cid, limit=limit_per_conv,
                    since=as_utc(state.watermark_at) - timedelta(seconds=1) if state and state.watermark_at else None,
                )
                _stage_messages(db, family_id, family_student_ids, group, messages)
                received = [at for m in messages if (at := _published_at(m))]
            except Exception as exc:
                db.rollback()
                group_errors.append(f"{cid}：读取失败（{type(exc).__name__}）")
            imported, parse_errors = _process_pending(db, family_id, group)
            items.extend(imported)
            group_errors.extend(parse_errors)
        state = db.scalar(select(DingTalkSyncState).filter_by(**scope))
        if state is None:
            state = DingTalkSyncState(**scope)
            db.add(state)
        if received:
            previous = [as_utc(state.watermark_at)] if state.watermark_at else []
            state.watermark_at = max(received + previous)
        if group_errors:
            state.status = "failed"
            state.last_error = group_errors[0]
            errors.extend(group_errors)
        else:
            successful_groups += 1
            state.status = "ok"
            state.last_success_at = datetime.now(timezone.utc)
            state.last_error = None
        db.commit()
    if errors:
        status = "partial" if items or successful_groups else "failed"
    else:
        status = "ok" if items else "no_new"
    return dict(result, status=status, synced_count=len(items))


def main() -> None:
    parser = argparse.ArgumentParser(description="Yami automatic DingTalk dws poller")
    parser.add_argument("--family", default=settings.family_id)
    parser.add_argument("--cid", action="append", default=[], help="Explicit conversation ID(s)")
    parser.add_argument("--once", action="store_true", help="Run a single sync pass and exit")
    parser.add_argument("--interval", type=int, default=120, help="Polling interval in seconds")
    args = parser.parse_args()

    cids = args.cid if args.cid else None
    while True:
        db = SessionLocal()
        try:
            summary = sync_family_via_dws(db, family_id=args.family, conversation_ids=cids)
            logger.info("Pass done: synced=%d errors=%d", summary.get("synced_count", 0), len(summary.get("errors", [])))
            if args.once:
                print(json.dumps(summary, ensure_ascii=False, indent=2))
                return
        except Exception:
            logger.exception("dws_poller pass crashed; retrying after sleep")
            if args.once:
                raise
        finally:
            db.close()
        time.sleep(max(30, args.interval))


if __name__ == "__main__":
    main()
