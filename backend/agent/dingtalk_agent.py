"""DingTalk Guardian Agent Harness — powered by Doubao Seed 2.1 (multimodal) + DeepSeek fallback.

Routes parent text messages, forwarded school notices (e.g. 需签字家长会通知),
and blackboard homework photos through structured LLM tool planning, then executes
each action deterministically against the family's DB.
"""
from __future__ import annotations

import base64
from datetime import datetime, timedelta, timezone
from difflib import SequenceMatcher
import json
import logging
import re
import urllib.request
import uuid
from typing import Any, Optional

from sqlalchemy import select
from sqlalchemy.orm import Session

from backend.config import settings
from backend.learning.dictation import start_dictation_from_request
from backend.models import Assignment, GrowthRecord, Student
from backend.reminders.service import schedule_or_reschedule_reminder
from backend.schemas import DingTalkBatchIn, DingTalkMessageIn
from backend.services.assignments import get_student_assignments
from backend.services.dingtalk_sync import ingest_dingtalk_batch

logger = logging.getLogger("yami.dingtalk_agent")

SYSTEM_PROMPT = """你是「芽米伴学」家长端智能管家，正在钉钉中与家长对话。
请根据家长发来的文字（和/或黑板作业图片、学校工作通知截图），理解家长的真实意图，并严格输出一个 JSON 对象（不要输出多余解释）：
{
  "intent": "sync_content | query_status | dictation | reminder | clear_assignments | chat",
  "reply_title": "简短标题（6-12字）",
  "reply_markdown": "面向家长的简洁清晰回复（Markdown，不要编造未入库的数据）",
  "actions": [
    {"type": "add_assignment", "subject": "数学/语文/英语/科学/其他", "content": "具体作业内容", "page_ref": "如P44或空", "submission_mode": "paper_next_day|dingtalk_online|none"},
    {"type": "revise_assignment", "subject": "数学/语文/英语/科学/其他", "content": "更正后的完整作业内容", "page_ref": "如P44或空"},
    {"type": "complete_assignment", "subject": "数学/语文/英语/科学/其他"},
    {"type": "record_unit_exam", "subject": "数学/语文/英语/科学", "unit_index": 3, "unit_title": "第3单元", "score": 92, "max_score": 100, "weak_points": ["具体错题/薄弱知识点"], "summary": "简短卷面掌握点评"},
    {"type": "set_timetable", "schedule": {"1": ["语文","数学","英语"], "2": ["数学","语文","体育"]}},
    {"type": "create_routine", "title": "下午接元宝放学", "time_hhmm": "17:10", "days_of_week": [1,2,3,4,5], "notify_dingtalk": true, "notify_mosaico": true},
    {"type": "add_todo", "subject": "家校通知", "content": "需家长签字/确认/回执的事项详情"},
    {"type": "add_praise", "subject": "数学/语文/英语/综合", "teacher_name": "如王老师", "title": "表扬主题", "content": "老师表扬或课堂表现原文"},
    {"type": "start_dictation", "utterance": "如：听写第3单元第4课组词"},
    {"type": "schedule_reminder", "minutes_from_now": 30, "label": "提醒内容"},
    {"type": "clear_assignments"}
  ]
}
规则：
1. 若图片或文字包含黑板各科作业（如语文/数学/英语），每个学科拆成独立的 add_assignment；空白栏不要生成。
2. 若老师对今天已布置的某科作业发出更正/删减/修改（如“更正：第5题不做”“改为第43页”），生成 revise_assignment 覆盖更新今天该科作业。
3. 若图片是单元测验卷/试卷/练习卷成绩与错题，生成 record_unit_exam，提取学科、单元号、分数、具体错题薄弱点（weak_points），自动更新单元掌握进度并生成次日巩固。
4. 若图片或文字是课程表，生成 set_timetable（键为"1"到"5"或"7"，值为每天课程列表）。
5. 若家长要求设置每天/工作日固定时间提醒（如接送、练琴、收拾书包），生成 create_routine。
6. 若包含【需签字】家长会通知、回执、缴费、带物品等需要家长处理的家校通知，生成 add_todo（会进入家长端「待办」）。
7. 若包含老师点名表扬或课堂表现反馈，生成 add_praise（会进入「教师表扬看板」）。
8. 若消息仅为无关闲聊、表情包、刷卡或纯查询，actions 置为空数组 []。
9. 若家长明确要求清空旧作业/演示作业，生成 clear_assignments。
10. 若家长或孩子说某科作业已完成/写完了，直接生成 complete_assignment 标记完成（充分信任孩子，无需拍照留证）。
"""


def _norm_text(s: str) -> str:
    # Strip punctuation, spaces, timestamps, and boilerplate suffixes for semantic dedup
    s = re.sub(r"20\d{2}-\d{2}-\d{2}(?:\s+\d{2}:\d{2}(?::\d{2})?)?", "", s or "")
    s = re.sub(r"[\s，。！？：；、,.!?:;（）()【】\[\]《》\"'·\-—]+", "", s)
    return s.lower()


def _is_duplicate_assignment(existing: list[Assignment], subject: str, content: str, page_ref: Optional[str] = None) -> bool:
    n_new = _norm_text(content)
    if not n_new:
        return True
    # Extract key bracketed title or exercise token if present (e.g. 【需签字】家长会通知 / 小练习十二 / P44)
    key_m = re.search(r"【[^】]+】[\u4e00-\u9fa5A-Za-z0-9]{2,14}", content)
    new_key = _norm_text(key_m.group(0)) if key_m else ""

    for ex in existing:
        if ex.subject != subject:
            continue
        n_ex = _norm_text(ex.content)
        if not n_ex:
            continue
        if n_new == n_ex or n_new in n_ex or n_ex in n_new:
            return True
        if new_key and len(new_key) >= 6 and new_key in n_ex:
            return True
        if page_ref and ex.page_ref and _norm_text(page_ref) == _norm_text(ex.page_ref):
            if SequenceMatcher(None, n_new, n_ex).ratio() >= 0.45:
                return True
        if SequenceMatcher(None, n_new, n_ex).ratio() >= 0.58:
            return True
    return False


def _is_duplicate_praise(existing: list[GrowthRecord], title: str, content: str) -> bool:
    n_new = _norm_text(f"{title} {content}")
    for g in existing:
        n_ex = _norm_text(f"{g.title} {g.content}")
        if n_new == n_ex or n_new in n_ex or n_ex in n_new:
            return True
        if SequenceMatcher(None, n_new, n_ex).ratio() >= 0.62:
            return True
    return False


def _extract_json_object(raw: str) -> Optional[dict[str, Any]]:
    s = (raw or "").strip()
    start = s.find("{")
    end = s.rfind("}")
    if start >= 0 and end > start:
        try:
            obj = json.loads(s[start : end + 1])
            if isinstance(obj, dict):
                return obj
        except Exception:
            return None
    return None


def _call_multimodal_doubao_seed(
    user_text: str,
    context_text: str,
    image_bytes: Optional[bytes] = None,
    mime_type: str = "image/jpeg",
) -> tuple[Optional[dict[str, Any]], str]:
    """Call Doubao Seed 2.1 (volc_plan /chat/completions OR Ark /responses) with optional image."""
    # Priority 1: Volcengine Plan (doubao-seed-2.1-pro, OpenAI-compatible multimodal)
    if settings.volc_plan_api_key:
        content_parts: list[dict[str, Any]] = []
        if image_bytes:
            b64 = base64.b64encode(image_bytes).decode("ascii")
            content_parts.append({"type": "image_url", "image_url": {"url": f"data:{mime_type};base64,{b64}"}})
        content_parts.append({"type": "text", "text": f"【当前孩子上下文】\n{context_text}\n\n【家长消息】\n{user_text or '请识别图片中的作业或家校通知'}"})
        payload = {
            "model": settings.volc_plan_model,
            "messages": [
                {"role": "system", "content": SYSTEM_PROMPT},
                {"role": "user", "content": content_parts},
            ],
            "temperature": 0.2,
            "max_tokens": 700,
        }
        req = urllib.request.Request(
            f"{settings.volc_plan_base_url.rstrip('/')}/chat/completions",
            data=json.dumps(payload).encode("utf-8"),
            headers={"Authorization": f"Bearer {settings.volc_plan_api_key}", "Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=25) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        raw = ((data.get("choices") or [{}])[0].get("message") or {}).get("content") or ""
        return _extract_json_object(str(raw)), f"volc_plan:{settings.volc_plan_model}"

    # Priority 2: Volcengine Ark Responses API (doubao-seed-2.1 / ark_seed_model)
    if settings.ark_api_key:
        input_parts: list[dict[str, Any]] = []
        if image_bytes:
            b64 = base64.b64encode(image_bytes).decode("ascii")
            input_parts.append({"type": "input_image", "image_url": f"data:{mime_type};base64,{b64}"})
        input_parts.append({"type": "input_text", "text": f"【当前孩子上下文】\n{context_text}\n\n【家长消息】\n{user_text or '请识别图片中的作业或家校通知'}"})
        payload = {
            "model": settings.ark_seed_model,
            "input": [
                {"role": "system", "content": SYSTEM_PROMPT},
                {"role": "user", "content": input_parts},
            ],
            "thinking": {"type": "disabled"},
            "max_output_tokens": 700,
        }
        req = urllib.request.Request(
            f"{settings.ark_base_url.rstrip('/')}/responses",
            data=json.dumps(payload).encode("utf-8"),
            headers={"Authorization": f"Bearer {settings.ark_api_key}", "Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=25) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        raw = ""
        for item in data.get("output") or []:
            if item.get("type") == "message":
                for c in item.get("content") or []:
                    if c.get("type") == "output_text" and c.get("text"):
                        raw += str(c["text"])
        return _extract_json_object(raw), f"doubao_seed:{settings.ark_seed_model}"

    return None, "none"


def _call_deepseek_text(user_text: str, context_text: str) -> tuple[Optional[dict[str, Any]], str]:
    """DeepSeek text fallback for DingTalk parent messages."""
    if not settings.deepseek_api_key:
        return None, "none"
    payload = {
        "model": settings.deepseek_chat_model,
        "messages": [
            {"role": "system", "content": SYSTEM_PROMPT},
            {"role": "user", "content": f"【当前孩子上下文】\n{context_text}\n\n【家长消息】\n{user_text}"},
        ],
        "temperature": 0.2,
        "max_tokens": 700,
    }
    req = urllib.request.Request(
        f"{settings.deepseek_base_url.rstrip('/')}/chat/completions",
        data=json.dumps(payload).encode("utf-8"),
        headers={"Authorization": f"Bearer {settings.deepseek_api_key}", "Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=20) as resp:
        data = json.loads(resp.read().decode("utf-8"))
    raw = ((data.get("choices") or [{}])[0].get("message") or {}).get("content") or ""
    return _extract_json_object(str(raw)), f"deepseek:{settings.deepseek_chat_model}"


def run_dingtalk_agent_turn(
    db: Session,
    *,
    family_id: str,
    student: Student,
    user_text: str,
    sender_nick: str = "家长",
    image_bytes: Optional[bytes] = None,
    mime_type: str = "image/jpeg",
    message_published_at: Optional[datetime] = None,
    import_only: bool = False,
    conversation_id: str = "dingtalk_agent",
    teacher_subject: str = "综合",
    commit: bool = True,
) -> Optional[dict[str, Any]]:
    """Run Doubao Seed 2.1 (multimodal) + DeepSeek Harness on a DingTalk message and execute actions.

    Returns a DingTalk markdown response dict (with `agent_provider` & `executed_actions`),
    or None if no LLM provider succeeded (caller falls back to deterministic rules).
    """
    asg_out = get_student_assignments(db, family_id=family_id, student_id=student.id)
    asg_lines = [
        f"- {a.subject}：{a.page_ref or ''} {a.content}（{'已完成' if a.completed else '进行中'} / 提交:{a.submission_status}）"
        for a in asg_out.assignments[:10]
    ]
    praise_rows = list(
        db.scalars(
            select(GrowthRecord)
            .where(
                GrowthRecord.family_id == family_id,
                GrowthRecord.student_id == student.id,
                GrowthRecord.deleted.is_(False),
                GrowthRecord.category.in_(("teacher_praise", "class_performance")),
            )
            .order_by(GrowthRecord.created_at.desc())
            .limit(5)
        )
    )
    praise_lines = [f"- {g.title}：{g.content}" for g in praise_rows]
    context_text = (
        f"学生：{student.name}（{student.grade}年级）\n"
        f"当前作业（{len(asg_out.assignments)}项）：\n" + ("\n".join(asg_lines) or "暂无") + "\n"
        f"近期老师表扬：\n" + ("\n".join(praise_lines) or "暂无")
    )

    plan: Optional[dict[str, Any]] = None
    used_provider = "none"
    if settings.hunyuan_api_key.strip():
        try:
            from backend.providers.llm import TencentHunyuanLLMProvider

            hy = TencentHunyuanLLMProvider()
            user_prompt = f"[家庭当前上下文]\n{context_text}\n\n[家长/老师消息]\n{user_text}"
            if image_bytes:
                raw, used_provider = hy.vision_analyze(
                    image_bytes=image_bytes,
                    mime_type=mime_type,
                    system_prompt=SYSTEM_PROMPT,
                    user_prompt=user_prompt,
                    max_tokens=1024,
                )
            else:
                raw, used_provider = hy.chat_completion(
                    [
                        {"role": "system", "content": SYSTEM_PROMPT},
                        {"role": "user", "content": user_prompt},
                    ],
                    max_tokens=1024,
                )
            plan = _extract_json_object(raw)
        except Exception as exc:
            logger.warning("Tencent Hunyuan DingTalk agent failed (%s), trying fallback providers", exc)

    if plan is None and settings.workbuddy_base_url.strip():
        try:
            from backend.providers.llm import OpenAICompatLLMProvider

            wb = OpenAICompatLLMProvider()
            user_prompt = f"[家庭当前上下文]\n{context_text}\n\n[家长/老师消息]\n{user_text}"
            if image_bytes:
                raw, used_provider = wb.vision_analyze(
                    image_bytes=image_bytes,
                    mime_type=mime_type,
                    system_prompt=SYSTEM_PROMPT,
                    user_prompt=user_prompt,
                    max_tokens=1024,
                )
            else:
                raw, used_provider = wb.chat_completion(
                    [
                        {"role": "system", "content": SYSTEM_PROMPT},
                        {"role": "user", "content": user_prompt},
                    ],
                    max_tokens=1024,
                )
            plan = _extract_json_object(raw)
        except Exception as exc:
            logger.warning("WorkBuddy DingTalk agent failed (%s), trying SaaS providers", exc)

    if plan is None:
        try:
            plan, used_provider = _call_multimodal_doubao_seed(
                user_text=user_text,
                context_text=context_text,
                image_bytes=image_bytes,
                mime_type=mime_type,
            )
        except Exception as exc:
            logger.warning("Doubao Seed DingTalk agent failed (%s), trying DeepSeek fallback", exc)

    if plan is None and not image_bytes:
        try:
            plan, used_provider = _call_deepseek_text(user_text=user_text, context_text=context_text)
        except Exception as exc:
            logger.warning("DeepSeek DingTalk agent failed (%s)", exc)

    if plan is None or not isinstance(plan.get("actions"), list):
        return None

    now = datetime.now(timezone.utc)
    actions = plan.get("actions") if isinstance(plan.get("actions"), list) else []
    executed: list[str] = []
    batch_msgs: list[DingTalkMessageIn] = []
    existing_asgs = list(
        db.scalars(
            select(Assignment).where(
                Assignment.family_id == family_id,
                Assignment.student_id == student.id,
            )
        )
    )

    from backend.services.task_ingestion import (
        compute_local_due_at,
        find_same_day_duplicate,
        revise_same_day_assignment,
    )

    for idx, act in enumerate(actions):
        if not isinstance(act, dict):
            continue
        atype = act.get("type")
        if import_only and atype not in {"add_assignment", "revise_assignment", "record_unit_exam", "set_timetable", "add_todo", "add_praise"}:
            continue
        if atype == "clear_assignments":
            for a in existing_asgs:
                db.delete(a)
            if commit:
                db.commit()
            else:
                db.flush()
            executed.append(f"已清空 {len(existing_asgs)} 条旧作业")
            existing_asgs = []
        elif atype == "revise_assignment":
            content = str(act.get("content") or "").strip()
            if not content:
                continue
            subj = str(act.get("subject") or teacher_subject).strip()[:16]
            pref = str(act.get("page_ref") or "").strip()[:32] or None
            pub_dt = message_published_at or now
            revised_asg = revise_same_day_assignment(
                db,
                family_id=family_id,
                student_id=student.id,
                subject=subj,
                new_content=content,
                published_at=pub_dt,
                source_message_id=f"rev_{uuid.uuid4().hex[:10]}_{idx}",
                page_ref=pref,
                commit=False,
            )
            if revised_asg is not None:
                executed.append(f"已更正作业（v{revised_asg.version}）：{subj} · {content}")
                continue
            # If no existing same-day assignment found, treat as a new assignment below
            atype = "add_assignment"

        if atype == "add_assignment":
            content = str(act.get("content") or "").strip()
            if not content:
                continue
            subj = str(act.get("subject") or teacher_subject).strip()[:16]
            pref = str(act.get("page_ref") or "").strip()[:32] or None
            pub_dt = message_published_at or now
            if find_same_day_duplicate(
                db,
                family_id=family_id,
                student_id=student.id,
                subject=subj,
                content=content,
                published_at=pub_dt,
                page_ref=pref,
                candidates=existing_asgs,
            ) is not None:
                executed.append(f"已存在相似作业，自动去重跳过：{subj} · {content[:24]}")
                continue
            smode = str(act.get("submission_mode") or "paper_next_day").strip()
            if smode not in ("paper_next_day", "dingtalk_online", "photo_upload", "none", "unknown"):
                smode = "paper_next_day"
            due_dt = compute_local_due_at(db, family_id, published_at=pub_dt, submission_mode=smode, content=content)
            batch_msgs.append(
                DingTalkMessageIn(
                    message_id=f"ag_{uuid.uuid4().hex[:10]}_{idx}",
                    sender_id="dingtalk_agent",
                    sender_name=sender_nick,
                    published_at=pub_dt,
                    subject=subj,
                    content=content,
                    page_ref=pref,
                    submission_mode=smode,
                    due_at=due_dt,
                )
            )
            # Track in-batch dedup as well
            existing_asgs.append(
                Assignment(
                    id="tmp", family_id=family_id, student_id=student.id,
                    source_conversation_id="", source_message_id="", sender_id="",
                    subject=subj, content=content, page_ref=pref,
                    published_at=pub_dt, expires_at=now,
                )
            )
            executed.append(f"录入作业：{subj} · {content}")
            from backend.services.unit_mastery import track_unit_progress_from_task

            track_unit_progress_from_task(
                db,
                family_id=family_id,
                student_id=student.id,
                subject=subj,
                content=content,
                page_ref=pref,
                commit=False,
            )
        elif atype == "complete_assignment":
            from backend.services.assignments import set_assignment_completed

            subj = str(act.get("subject") or teacher_subject or "").strip()
            today = get_student_assignments(
                db, family_id=family_id, student_id=student.id, subject=subj or None, today_only=True
            )
            target = next((a for a in today.assignments if not a.completed), None)
            if target is not None:
                asg = db.get(Assignment, target.id)
                if asg is not None:
                    coins = set_assignment_completed(db, asg, True, now)
                    executed.append(f"已完成：{asg.subject} · {asg.content[:24]}（无需留证，宠粮币+{coins}）")
            else:
                executed.append(f"未找到待完成的{subj or ''}作业")
        elif atype == "record_unit_exam":
            from backend.services.unit_mastery import record_unit_exam_result

            ex = record_unit_exam_result(
                db,
                family_id=family_id,
                student_id=student.id,
                subject=str(act.get("subject") or teacher_subject),
                unit_index=int(act.get("unit_index") or 1),
                unit_title=str(act.get("unit_title") or ""),
                score=int(act["score"]) if act.get("score") is not None else None,
                max_score=int(act.get("max_score") or 100),
                weak_points=act.get("weak_points") if isinstance(act.get("weak_points"), list) else [],
                summary=str(act.get("summary") or ""),
                source_kind="exam_photo" if image_bytes else "parent_manual",
                commit=False,
            )
            executed.append(
                f"记录单元卷：{ex['subject']}·{ex['unit_title']}（{ex['mastery_level']}，生成 {ex['queued_review_items']} 条巩固）"
            )
        elif atype == "set_timetable":
            from backend.services.timetable import save_timetable

            sched = act.get("schedule")
            if isinstance(sched, dict) and sched:
                save_timetable(db, family_id=family_id, student_id=student.id, schedule=sched, commit=False)
                executed.append(f"已更新课表（{len(sched)} 天）")
        elif atype == "create_routine":
            from backend.services.routines import create_routine

            r_title = str(act.get("title") or "").strip()
            r_time = str(act.get("time_hhmm") or "").strip()
            if r_title and r_time:
                rtn = create_routine(
                    db,
                    family_id=family_id,
                    student_id=student.id,
                    title=r_title,
                    time_hhmm=r_time,
                    days_of_week=act.get("days_of_week") if isinstance(act.get("days_of_week"), list) else [1, 2, 3, 4, 5],
                    notify_dingtalk=bool(act.get("notify_dingtalk", True)),
                    notify_mosaico=bool(act.get("notify_mosaico", True)),
                    commit=False,
                )
                executed.append(f"已创建定时提醒：{rtn['time_hhmm']} · {rtn['title']}")
        elif atype == "add_todo":
            content = str(act.get("content") or "").strip()
            if not content:
                continue
            subj = str(act.get("subject") or "家校通知").strip()[:16]
            pub_dt = message_published_at or now
            if find_same_day_duplicate(
                db,
                family_id=family_id,
                student_id=student.id,
                subject=subj,
                content=content,
                published_at=pub_dt,
                candidates=existing_asgs,
            ) is not None:
                executed.append(f"已存在相同待办，自动去重跳过：{content[:26]}")
                continue
            asg = Assignment(
                id=f"todo_{uuid.uuid4().hex[:10]}",
                family_id=family_id,
                student_id=student.id,
                source_conversation_id=conversation_id,
                source_message_id=f"todo_{uuid.uuid4().hex[:10]}",
                sender_id=f"parent:{sender_nick}",
                sender_name=sender_nick,
                subject=subj,
                content=content,
                submission_mode="unknown",
                needs_parent_confirm=True,
                unclear_reason="需家长确认或签字的家校通知",
                published_at=pub_dt,
                expires_at=pub_dt + timedelta(days=7),
            )
            db.add(asg)
            db.flush()
            existing_asgs.append(asg)
            executed.append(f"加入待办：{subj} · {content}")
        elif atype == "add_praise":
            content = str(act.get("content") or "").strip()
            if not content:
                continue
            subj = str(act.get("subject") or "综合").strip()[:16]
            teacher = str(act.get("teacher_name") or "任课老师").strip()[:24]
            title = str(act.get("title") or f"{subj}课堂表扬").strip()[:60]
            if _is_duplicate_praise(praise_rows, title, content):
                executed.append(f"已存在相同表扬记录，自动去重跳过：{title}")
                continue
            rec = GrowthRecord(
                id=f"gr_dt_{uuid.uuid4().hex[:10]}",
                family_id=family_id,
                student_id=student.id,
                category="teacher_praise",
                title=title,
                content=content,
                evidence=f"钉钉同步 · {subj} · {teacher}",
                topic_id="class_performance",
                source_kind="dingtalk_class_group",
                created_at=message_published_at or now,
                verified=False,
                deleted=False,
            )
            db.add(rec)
            db.flush()
            praise_rows.append(rec)
            executed.append(f"记入教师表扬：{teacher} · {title}")
        elif atype == "start_dictation":
            utt = str(act.get("utterance") or user_text).strip()
            sess, spoken = start_dictation_from_request(
                db,
                family_id=family_id,
                student_id=student.id,
                utterance=utt,
                source="parent_dingtalk",
            )
            executed.append(f"听写：{'已下发' if sess else '待补充词表'}（{spoken[:40]}）")
        elif atype == "schedule_reminder":
            mins = max(1, min(720, int(act.get("minutes_from_now") or 15)))
            label = str(act.get("label") or user_text)[:120]
            schedule_or_reschedule_reminder(
                db,
                idempotency_key=f"dtag:{family_id}:{student.id}:{uuid.uuid4().hex[:8]}",
                family_id=family_id,
                student_id=student.id,
                kind="check",
                anchor_label=label,
                scheduled_for=now + timedelta(minutes=mins),
            )
            executed.append(f"预约提醒：{mins}分钟后 · {label}")

    if batch_msgs:
        ingest_dingtalk_batch(
            db,
            DingTalkBatchIn(
                family_id=family_id,
                student_id=student.id,
                conversation_id=conversation_id,
                authorized_teachers={"dingtalk_agent": teacher_subject},
                page_complete=commit,
                watermark_at=now,
                messages=batch_msgs,
            ),
            now=now,
            commit=False,
        )
    if commit:
        db.commit()

    title = str(plan.get("reply_title") or "芽米已处理").strip()
    md = str(plan.get("reply_markdown") or "").strip()
    if executed:
        md += "\n\n**已执行同步：**\n" + "\n".join(f"- {e}" for e in executed)
    if not md:
        md = f"已收到您的消息（{used_provider}）。"

    return {
        "msgtype": "markdown",
        "markdown": {"title": title, "text": md},
        "agent_provider": used_provider,
        "executed_actions": executed,
        "intent": plan.get("intent", "chat"),
    }
