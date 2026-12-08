"""DingTalk Stream Mode bridge (outbound WebSocket — no public domain or ngrok required).

Usage:
    .venv/bin/python -m backend.adapters.dingtalk_stream

Class-group messages are imported for the configured student and teacher.
Direct messages from configured guardian IDs can issue family commands.
"""
from __future__ import annotations

import asyncio
import json
import logging
import os
import time
import urllib.request
from pathlib import Path
from typing import Optional

import dingtalk_stream
from dingtalk_stream import AckMessage, ChatbotHandler, ChatbotMessage, Credential, DingTalkStreamClient

from sqlalchemy import select
from sqlalchemy.exc import IntegrityError

from backend.agent.dingtalk_agent import run_dingtalk_agent_turn
from backend.api.main import handle_guardian_dingtalk_message, import_dingtalk_image
from backend.db import SessionLocal
from backend.models import DingTalkClassGroup, DingTalkImport, Family, Student

logging.basicConfig(level=logging.INFO, format="%(asctime)s [YAMI_DINGTALK] %(levelname)s %(message)s")
logger = logging.getLogger("yami.dingtalk_stream")


def _load_dotenv() -> None:
    env_path = Path(__file__).resolve().parents[2] / ".env"
    if not env_path.exists():
        return
    for raw_line in env_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        os.environ.setdefault(k.strip(), v.strip().strip('"').strip("'"))


def _resolve_credentials() -> tuple[str, str, str]:
    _load_dotenv()
    family_id = os.environ.get("YAMI_FAMILY_ID", "fam_a")
    client_id = os.environ.get("DINGTALK_CLIENT_ID", "").strip()
    client_secret = os.environ.get("DINGTALK_CLIENT_SECRET", "").strip()
    if client_id and client_secret:
        return family_id, client_id, client_secret

    db = SessionLocal()
    try:
        fam = db.get(Family, family_id)
        if fam and fam.dingtalk_app_id and fam.dingtalk_app_secret:
            return family_id, fam.dingtalk_app_id.strip(), fam.dingtalk_app_secret.strip()
    finally:
        db.close()

    raise RuntimeError(
        "Missing DINGTALK_CLIENT_ID / DINGTALK_CLIENT_SECRET. "
        "Set them in .env or in Guardian Web -> Settings -> DingTalk Integration."
    )


class YamiDingTalkBotHandler(ChatbotHandler):
    def __init__(
        self,
        family_id: str,
        client_id: str,
        client_secret: str,
    ):
        super().__init__()
        self.family_id = family_id
        self.client_id = client_id
        self.client_secret = client_secret
        self.guardian_ids = {
            value.strip() for value in os.environ.get("YAMI_DINGTALK_GUARDIAN_IDS", "").split(",") if value.strip()
        }
        self._token: str = ""
        self._token_exp: float = 0.0

    def _get_access_token(self) -> str:
        now = time.time()
        if self._token and now < self._token_exp - 60:
            return self._token
        req = urllib.request.Request(
            "https://api.dingtalk.com/v1.0/oauth2/accessToken",
            data=json.dumps({"appKey": self.client_id, "appSecret": self.client_secret}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=12) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        self._token = data["accessToken"]
        self._token_exp = now + int(data.get("expireIn", 7200))
        return self._token

    def _download_dingtalk_image(self, download_code: str, robot_code: str) -> tuple[bytes, str]:
        token = self._get_access_token()
        req = urllib.request.Request(
            "https://api.dingtalk.com/v1.0/robot/messageFiles/download",
            data=json.dumps({"downloadCode": download_code, "robotCode": robot_code or self.client_id}).encode("utf-8"),
            headers={
                "Content-Type": "application/json",
                "x-acs-dingtalk-access-token": token,
            },
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=15) as resp:
            meta = json.loads(resp.read().decode("utf-8"))
        dl_url = meta.get("downloadUrl")
        if not dl_url:
            raise RuntimeError(f"DingTalk downloadUrl missing: {meta}")
        with urllib.request.urlopen(dl_url, timeout=20) as img_resp:
            mime = (img_resp.headers.get("Content-Type") or "image/jpeg").split(";")[0].strip()
            return img_resp.read(), mime

    def _upload_dingtalk_image(self, image_bytes: bytes, mime: str = "image/jpeg") -> str:
        """Upload captured JPEG/PNG to DingTalk OpenAPI media/upload and return media_id."""
        token = self._get_access_token()
        boundary = f"----YamiBoundary{int(time.time() * 1000)}"
        ext = "png" if "png" in (mime or "").lower() else "jpg"
        body = (
            f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="media"; filename="desk_check.{ext}"\r\n'
            f"Content-Type: {mime or 'image/jpeg'}\r\n\r\n"
        ).encode("utf-8") + image_bytes + f"\r\n--{boundary}--\r\n".encode("utf-8")
        req = urllib.request.Request(
            f"https://oapi.dingtalk.com/media/upload?access_token={token}&type=image",
            data=body,
            headers={"Content-Type": f"multipart/form-data; boundary={boundary}"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=15) as resp:
            meta = json.loads(resp.read().decode("utf-8"))
        media_id = str(meta.get("media_id") or "")
        if not media_id:
            raise RuntimeError(f"DingTalk media upload failed: {meta}")
        return media_id

    def _extract_images_and_text(self, raw_data: dict, incoming: ChatbotMessage) -> tuple[list[str], str]:
        msgtype = raw_data.get("msgtype") or getattr(incoming, "message_type", "text")
        download_codes: list[str] = []
        texts: list[str] = []

        if msgtype == "picture":
            pic = raw_data.get("content") or {}
            if isinstance(pic, dict) and pic.get("downloadCode"):
                download_codes.append(pic["downloadCode"])
        elif msgtype == "richText":
            rt = (raw_data.get("content") or {}).get("richText") or []
            for seg in rt:
                if not isinstance(seg, dict):
                    continue
                if seg.get("downloadCode"):
                    download_codes.append(seg["downloadCode"])
                elif seg.get("text"):
                    texts.append(str(seg["text"]).strip())
        else:
            if incoming.text and incoming.text.content:
                texts.append(incoming.text.content.strip())

        return download_codes, " ".join(t for t in texts if t).strip()

    def _process_sync(self, callback: dingtalk_stream.CallbackMessage):
        raw_data = callback.data or {}
        incoming = ChatbotMessage.from_dict(raw_data)
        sender = incoming.sender_nick or "家长"
        conv_id = incoming.conversation_id or ""
        robot_code = raw_data.get("robotCode") or self.client_id
        download_codes, text = self._extract_images_and_text(raw_data, incoming)

        sender_ids = {str(raw_data.get(key) or "") for key in ("senderId", "senderStaffId")} - {""}
        conv_type = str(raw_data.get("conversationType") or "")
        personal = conv_type == "1"
        is_authorized_guardian = bool(sender_ids & self.guardian_ids)

        try:
            with SessionLocal() as db:
                groups = (
                    list(
                        db.scalars(
                            select(DingTalkClassGroup).where(
                                DingTalkClassGroup.family_id == self.family_id,
                                DingTalkClassGroup.conversation_id == conv_id,
                            )
                        )
                    )
                    if conv_id and not personal
                    else []
                )
                if groups:
                    matched = False
                    stream_msg_id = str(raw_data.get("msgId") or "").strip()
                    for group in groups:
                        subject = next((group.teachers[uid] for uid in sorted(sender_ids) if uid in group.teachers), None)
                        if not subject:
                            continue
                        student = db.get(Student, group.student_id)
                        if student is None or student.family_id != self.family_id:
                            continue
                        if stream_msg_id:
                            already = db.scalar(
                                select(DingTalkImport.message_id).where(
                                    DingTalkImport.family_id == self.family_id,
                                    DingTalkImport.conversation_id == conv_id,
                                    DingTalkImport.message_id == stream_msg_id,
                                )
                            )
                            if already is not None:
                                continue
                        matched = True
                        img_bytes, mime = self._download_dingtalk_image(download_codes[0], robot_code) if download_codes else (None, "image/jpeg")
                        result = run_dingtalk_agent_turn(
                            db, family_id=self.family_id, student=student, user_text=text, sender_nick=sender,
                            image_bytes=img_bytes, mime_type=mime, import_only=True,
                            conversation_id=conv_id, teacher_subject=subject,
                        )
                        if result is None:
                            logger.warning("DingTalk class import could not parse the message")
                        elif stream_msg_id:
                            try:
                                with db.begin_nested():
                                    db.add(
                                        DingTalkImport(
                                            family_id=self.family_id,
                                            student_id=student.id,
                                            conversation_id=conv_id,
                                            message_id=stream_msg_id,
                                            pending_message=None,
                                        )
                                    )
                                    db.flush()
                                db.commit()
                            except IntegrityError:
                                db.rollback()
                    # Class imports are silent to avoid publishing student records into the class group.
                    logger.info("class_group_import conv_id=%s matched=%s", conv_id, matched)
                    return AckMessage.STATUS_OK, "imported" if matched else "ignored"

                if not is_authorized_guardian:
                    logger.warning(
                        "Ignored DingTalk message from unauthorized sender=%s sender_ids=%s conv_type=%s conv_id=%s "
                        "(add sender_id to YAMI_DINGTALK_GUARDIAN_IDS in .env to authorize)",
                        sender,
                        sorted(sender_ids),
                        conv_type,
                        conv_id,
                    )
                    return AckMessage.STATUS_OK, "ignored"

                logger.info("guardian_reply personal=%s conv_id=%s sender=%s", personal, conv_id, sender)
                if download_codes:
                    img_bytes, mime = self._download_dingtalk_image(download_codes[0], robot_code)
                    data = import_dingtalk_image(db, self.family_id, img_bytes, mime, None, sender, text)
                else:
                    data = handle_guardian_dingtalk_message(
                        db,
                        self.family_id,
                        {
                            "senderNick": sender,
                            "conversationId": conv_id,
                            "text": {"content": text},
                            "wait_seconds": 15.0,
                            "cross_process_camera": True,
                        },
                    )
        except Exception:
            logger.exception("DingTalk message handling failed")
            if is_authorized_guardian:
                self.reply_text("芽米暂时无法处理这条消息，请稍后重试。", incoming)
            return AckMessage.STATUS_OK, "processing_error"

        if data.get("msgtype") == "markdown" and isinstance(data.get("markdown"), dict):
            md = data["markdown"]
            md_text = md.get("text", "")
            if data.get("photo_b64"):
                try:
                    import base64 as _b64

                    img_bytes = _b64.b64decode(data["photo_b64"])
                    media_id = self._upload_dingtalk_image(img_bytes, data.get("photo_mime") or "image/jpeg")
                    md_text = f"![书桌现场照片]({media_id})\n\n" + md_text
                except Exception as exc:
                    logger.warning("DingTalk photo upload failed, sending text summary only: %s", exc)
                    md_text = md_text + "\n\n> 图片上传钉钉失败，已仅发送文字观察结果。"
            self.reply_markdown(md.get("title", "芽米回复"), md_text, incoming)
        else:
            reply_txt = (data.get("text") or {}).get("content") or str(data)
            self.reply_text(reply_txt, incoming)
        return AckMessage.STATUS_OK, "OK"

    async def process(self, callback: dingtalk_stream.CallbackMessage):
        return await asyncio.to_thread(self._process_sync, callback)


def main() -> None:
    try:
        family_id, client_id, client_secret = _resolve_credentials()
    except RuntimeError as exc:
        logger.info("DingTalk Stream skipped: %s", exc)
        return
    logger.info("Starting DingTalk Stream client for family %s", family_id)
    credential = Credential(client_id, client_secret)
    client = DingTalkStreamClient(credential)
    client.register_callback_handler(
        ChatbotMessage.TOPIC,
        YamiDingTalkBotHandler(family_id, client_id, client_secret),
    )
    client.start_forever()


if __name__ == "__main__":
    main()
