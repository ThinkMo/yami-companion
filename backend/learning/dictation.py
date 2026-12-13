from __future__ import annotations

from dataclasses import dataclass
from datetime import date, datetime, timedelta, timezone
import re
from typing import Literal, Optional
import uuid

from sqlalchemy import select, update
from sqlalchemy.orm import Session

from backend.models import DictationSession, DictationWord, LearningEvent, ReviewItem, Student, StudentSkillConfig
from backend.services.study_calendar import family_zone, local_day


def utcnow() -> datetime:
    return datetime.now(timezone.utc)


@dataclass(frozen=True)
class CurriculumDictationPack:
    pack_id: str
    subject: Literal["语文", "英语"]
    grade: int
    textbook_version: str
    unit: int
    lesson: Optional[int]
    title: str
    words: list[tuple[str, str]]  # (word, context/meaning for voice dictation)


# Verified teaching material bank keyed by (subject, textbook_version, grade, unit, lesson)
CURRICULUM_DICTATION_BANK: list[CurriculumDictationPack] = [
    CurriculumDictationPack(
        pack_id="zh_renjiao_g4_u3_l4",
        subject="语文",
        grade=4,
        textbook_version="人教版",
        unit=3,
        lesson=4,
        title="四年级人教版 · 语文第3单元第4课组词",
        words=[
            ("均匀", "铺得很均匀的均匀"),
            ("重叠", "叶子重叠在一起的重叠"),
            ("空隙", "叶柄之间的空隙"),
            ("牢固", "攀附得很牢固的牢固"),
            ("休想", "休想拉下它的休想"),
            ("住宅", "蟋蟀的住宅"),
        ],
    ),
    CurriculumDictationPack(
        pack_id="zh_renjiao_g4_l8",
        subject="语文",
        grade=4,
        textbook_version="人教版",
        unit=2,
        lesson=8,
        title="四年级人教版 · 语文第8课生字词",
        words=[
            ("观察", "观察植物的观察"),
            ("均匀", "铺得很均匀的均匀"),
            ("重叠", "叶子重叠在一起的重叠"),
            ("空隙", "叶柄之间的空隙"),
        ],
    ),
    CurriculumDictationPack(
        pack_id="en_renjiao_g4_u3",
        subject="英语",
        grade=4,
        textbook_version="人教版",
        unit=3,
        lesson=None,
        title="四年级人教版 · 英语 Unit 3 单词",
        words=[
            ("library", "图书馆"),
            ("playground", "操场"),
            ("weather", "天气"),
            ("breakfast", "早餐"),
        ],
    ),
]


@dataclass(frozen=True)
class DictationPromptOut:
    session_id: str
    status: str  # in_progress | self_check | completed
    index: int
    total: int
    spoken_text: str
    screen_text: str  # Minimal screen status; NEVER reveals spelling during active dictation!
    reveal_words: list[dict[str, str]]


def _parse_cn_or_arabic_int(token: str) -> int:
    token = (token or "").strip()
    if not token:
        return 0
    if token.isdigit():
        return int(token)
    digits = {"零": 0, "〇": 0, "一": 1, "二": 2, "两": 2, "三": 3, "四": 4, "五": 5, "六": 6, "七": 7, "八": 8, "九": 9}
    if token in digits:
        return digits[token]
    if token == "十":
        return 10
    if "十" in token:
        left, right = token.split("十", 1)
        tens = digits.get(left, 1) if left else 1
        ones = digits.get(right, 0) if right else 0
        return tens * 10 + ones
    return 0


def _normalize_cn_numbers(text: str) -> str:
    """Normalize Chinese numerals and spaces around group/unit/lesson labels (e.g. '第十七组' -> '第17组')."""
    s = re.sub(r"\s+", "", text or "")

    def _repl(m: re.Match[str]) -> str:
        prefix, num_tok, suffix = m.group(1), m.group(2), m.group(3)
        val = _parse_cn_or_arabic_int(num_tok)
        return f"{prefix}{val}{suffix}" if val > 0 else m.group(0)

    return re.sub(r"(第)([0-9一二两三四五六七八九十]+)([组课单元]?)", _repl, s)


def lookup_curriculum_dictation(
    *,
    textbook_version: str,
    grade: int,
    utterance: str,
) -> Optional[CurriculumDictationPack]:
    """
    Resolve natural-language dictation request (from DingTalk parent message or child voice)
    such as '听写第3单元第4课组词', '听写第8课生字', '听写英语 Unit 3 单词'
    against verified curriculum teaching materials for the student's grade & textbook version.
    """
    text = (utterance or "").strip()
    is_english = ("英语" in text) or bool(re.search(r"unit\s*\d+", text, re.IGNORECASE))

    unit_m = re.search(r"第\s*([0-9一二三四五六七八九十]+)\s*单元|unit\s*(\d+)", text, re.IGNORECASE)
    lesson_m = re.search(r"第\s*([0-9一二三四五六七八九十]+)\s*课", text)

    unit = _parse_cn_or_arabic_int(unit_m.group(1) or unit_m.group(2)) if unit_m else None
    lesson = _parse_cn_or_arabic_int(lesson_m.group(1)) if lesson_m else None
    target_subject = "英语" if is_english else "语文"

    from backend.services.textbook_catalog import parse_subject_textbooks

    tb_raw = (textbook_version or "").strip()
    if tb_raw.startswith("{"):
        tb_map = parse_subject_textbooks(tb_raw)
        tb_resolved = tb_map.get("english" if is_english else "chinese") or "人教版"
    else:
        tb_resolved = tb_raw or "人教版"
    # Normalize common aliases (统编版 / 人教版 PEP -> 人教版)
    tb_norm = "人教版" if any(k in tb_resolved for k in ("人教", "统编", "部编")) else tb_resolved

    for pack in CURRICULUM_DICTATION_BANK:
        if pack.subject != target_subject:
            continue
        if pack.grade != grade or (pack.textbook_version != tb_resolved and pack.textbook_version != tb_norm):
            continue
        if unit is not None and lesson is not None:
            if pack.unit == unit and pack.lesson == lesson:
                return pack
        elif unit is not None and pack.unit == unit and pack.lesson is None:
            return pack
        elif lesson is not None and pack.lesson == lesson:
            return pack
    return None


def skill_enabled(db: Session, student_id: str, skill_name: str) -> bool:
    enabled = db.scalar(select(StudentSkillConfig.enabled).where(
        StudentSkillConfig.student_id == student_id, StudentSkillConfig.skill_name == skill_name,
    ))
    return enabled is not False


def require_dictation_enabled(db: Session, student_id: str) -> None:
    if not skill_enabled(db, student_id, "voice-dictation"):
        raise PermissionError("听写技能已暂停")


def create_dictation_session(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    subject: Literal["语文", "英语"],
    source: Literal["parent_dingtalk", "student_initiated"],
    title: str,
    words: list[tuple[str, str]],
) -> DictationSession:
    student = db.get(Student, student_id)
    if student is None or student.family_id != family_id:
        raise PermissionError("student_outside_family")
    require_dictation_enabled(db, student_id)
    if not words or any(not word.strip() for word, _ in words):
        raise ValueError("词表不能为空")

    db.scalar(select(Student.id).where(Student.id == student_id).with_for_update())
    db.execute(update(DictationSession).where(
        DictationSession.student_id == student_id,
        DictationSession.status == "in_progress",
    ).values(status="replaced"))

    sess = DictationSession(
        id=f"dict_{uuid.uuid4().hex[:12]}",
        family_id=family_id,
        student_id=student_id,
        subject=subject,
        source=source,
        title=title.strip(),
        current_index=0,
        received_at=utcnow() if source == "student_initiated" else None,
        status="in_progress",
    )
    db.add(sess)
    db.flush()
    for idx, (w, hint) in enumerate(words):
        db.add(
            DictationWord(
                session_id=sess.id,
                order_index=idx,
                word=w.strip(),
                hint_or_meaning=hint.strip(),
            )
        )
    db.commit()
    db.refresh(sess)
    return sess


def _extract_explicit_word_list(
    utterance: str,
) -> tuple[str, Literal["语文", "英语"], list[tuple[str, str]]]:
    """Parse explicit dictation words provided inline or line-by-line by a parent.

    Supports formats such as:
      - "就是听写一下词语；第 17 组：\n\n崇山峻岭\n盘旋\n扩建\n修筑"
      - "听写：崇山峻岭、盘旋、扩建、修筑"
      - "听写英语单词：apple, banana, library"
    """
    raw = (utterance or "").strip()
    if not raw:
        return "家长自定义听写", "语文", []

    # Extract human-friendly title (e.g. "第17组听写" or "第17、18组听写")
    title = "家长自定义听写"
    group_matches = re.findall(r"第\s*([0-9一二两三四五六七八九十]+)\s*([组课单元]+)", raw)
    if group_matches:
        nums: list[str] = []
        unit_label = group_matches[0][1]
        for num_tok, _ in group_matches:
            n = _parse_cn_or_arabic_int(num_tok)
            label = str(n) if n > 0 else num_tok
            if label not in nums:
                nums.append(label)
        title = f"第{'、'.join(nums)}{unit_label}听写"

    lines = [ln.strip() for ln in raw.splitlines() if ln.strip()]
    candidates: list[str] = []

    if len(lines) >= 2:
        # Multi-line input: drop instruction/group-header lines containing 听写 / 词语 / 单词 / 第X组：
        for idx, ln in enumerate(lines):
            is_header = (
                ln.endswith((":", "："))
                or bool(re.fullmatch(r"第\s*[0-9一二两三四五六七八九十]+\s*[组课单元]+\s*[:：]?", ln))
                or (idx == 0 and any(k in ln for k in ("听写", "词语", "单词", "生字", "默写")))
            )
            if is_header:
                # Also capture any words after a colon on the header line
                if ":" in ln or "：" in ln:
                    tail = re.split(r"[:：]", ln, maxsplit=1)[1].strip()
                    if tail:
                        candidates.extend(re.split(r"[、,，;；\s]+", tail))
                continue
            cleaned = re.sub(r"^(?:\d+[\.\)、\)\s]+|[-•*]\s*)", "", ln).strip()
            if cleaned:
                # A line might contain multiple words separated by 、/,/spaces
                parts = [p.strip() for p in re.split(r"[、,，;；]+", cleaned) if p.strip()]
                candidates.extend(parts)
    else:
        # Single-line input: only extract explicit words if there is a colon or multiple delimiters
        body = raw
        if ":" in body or "：" in body:
            body = re.split(r"[:：]", body, maxsplit=1)[1].strip()
        elif any(sep in body for sep in ("、", ",", "，")):
            body = re.sub(r"^.*?听写(?:一下|词语|生字|单词|英文|语文|英语)?", "", body).strip(" ：:，,；;")
        else:
            body = ""
        if body:
            for p in re.split(r"[、,，;；\s]+", body):
                cleaned = re.sub(r"^(?:\d+[\.\)、\)]+)", "", p).strip()
                if cleaned:
                    candidates.append(cleaned)

    # Filter out noise / non-word sentences; keep valid Chinese/English dictation words
    words: list[tuple[str, str]] = []
    seen: set[str] = set()
    en_count = 0
    for c in candidates:
        c = c.strip("。！？.!?\"'“”()（）")
        if not c or len(c) > 28:
            continue
        if any(bad in c for bad in ("听写", "帮我", "孩子", "请问", "词表", "单元", "第", "组")):
            # Skip instructional phrases unless it's a pure short word like "第一"
            if len(c) > 3:
                continue
        if c in seen:
            continue
        seen.add(c)
        if re.fullmatch(r"[A-Za-z][A-Za-z\s'-]{0,24}", c):
            en_count += 1
        words.append((c, ""))

    # Require at least 2 words (or 1 word on explicit multi-line list) to avoid false triggers
    if len(words) < 2 and len(lines) < 2:
        return title, "语文", []

    subject: Literal["语文", "英语"] = (
        "英语" if (en_count > len(words) / 2 or re.search(r"英语|英文|单词", raw, re.IGNORECASE)) else "语文"
    )
    return title, subject, words


def _find_existing_dictation_session(
    db: Session,
    *,
    student_id: str,
    utterance: str,
) -> Optional[DictationSession]:
    """Find a previously saved dictation session (e.g. parent-provided custom word list) matching utterance."""
    sessions = list(
        db.scalars(
            select(DictationSession)
            .where(DictationSession.student_id == student_id)
            .order_by(DictationSession.created_at.desc())
            .limit(15)
        )
    )
    if not sessions:
        return None

    def references(text: str) -> set[tuple[str, str]]:
        norm = _normalize_cn_numbers(text).lower()
        refs = {(unit, n) for numbers, unit in re.findall(r"第([\d、,，和与]+)(单元|课|组)", norm)
                for n in re.findall(r"\d+", numbers)}
        refs.update(("单元", n) for n in re.findall(r"unit\s*(\d+)", norm))
        return refs

    requested = references(utterance)
    subject = "英语" if re.search(r"英文|英语|单词|unit", utterance, re.I) else None
    if "语文" in utterance or "生字" in utterance:
        subject = "语文"
    for session in sessions:
        if subject and session.subject != subject:
            continue
        if requested and requested.issubset(references(session.title)):
            return session
        if not requested and session.status == "in_progress" and re.fullmatch(
            r"(?:请|帮我|现在)?(?:开始|继续)?(?:语文|英语)?听写(?:词语|单词)?[。！! ]*", utterance.strip()
        ):
            return session
    return None


def start_dictation_from_request(
    db: Session,
    *,
    family_id: str,
    student_id: str,
    utterance: str,
    source: Literal["parent_dingtalk", "student_initiated"],
) -> tuple[Optional[DictationSession], str]:
    """
    End-to-end natural-language dictation entry:
    1. If the message itself provides an explicit word list, create a new custom session.
    2. Checks verified curriculum bank by grade/textbook/unit/lesson.
    3. Checks previously saved dictation sessions (e.g. parent-provided custom word lists via DingTalk).
    4. Otherwise returns an honest missing-material message.
    """
    student = db.get(Student, student_id)
    if student is None or student.family_id != family_id:
        raise PermissionError("student_outside_family")

    require_dictation_enabled(db, student_id)

    # 1. Explicit word list directly provided in this message
    custom_title, custom_subject, explicit_words = _extract_explicit_word_list(utterance)
    if explicit_words:
        sess = create_dictation_session(
            db,
            family_id=family_id,
            student_id=student_id,
            subject=custom_subject,
            source=source,
            title=custom_title,
            words=explicit_words,
        )
        first = dictation_action(db, session_id=sess.id, action="current")
        return sess, f"好，开始{custom_title}，共 {len(explicit_words)} 个词。准备好纸笔，{first.spoken_text}"

    # 2. Verified curriculum bank lookup
    pack = lookup_curriculum_dictation(
        textbook_version=student.textbook_version,
        grade=student.grade,
        utterance=utterance,
    )
    if pack is not None:
        active = get_active_dictation(db, student_id=student_id)
        if source == "student_initiated" and active and active.title == pack.title and active.subject == pack.subject:
            sess = active
            if sess.received_at is None:
                sess.received_at = utcnow()
                db.commit()
        else:
            sess = create_dictation_session(
                db, family_id=family_id, student_id=student_id, subject=pack.subject,
                source=source, title=pack.title, words=pack.words,
            )
        first = dictation_action(db, session_id=sess.id, action="current")
        return sess, f"好，开始{pack.title}，共 {len(pack.words)} 个词。准备好纸笔，{first.spoken_text}"

    # 3. Existing saved dictation session (e.g. parent sent custom words via DingTalk earlier)
    existing = _find_existing_dictation_session(db, student_id=student_id, utterance=utterance)
    if existing is not None:
        zone = family_zone(db, family_id)
        today = local_day(utcnow(), zone)
        if existing.status != "in_progress" or local_day(existing.created_at, zone) != today:
            existing = create_dictation_session(
                db, family_id=family_id, student_id=student_id, subject=existing.subject,
                source=source, title=existing.title, words=[(w.word, w.hint_or_meaning) for w in existing.words],
            )
        elif source == "student_initiated" and existing.received_at is None:
            existing.received_at = utcnow()
            db.commit()
        first = dictation_action(db, session_id=existing.id, action="current")
        return existing, f"好，开始{existing.title}，共 {len(existing.words)} 个词。准备好纸笔，{first.spoken_text}"

    from backend.services.textbook_catalog import parse_subject_textbooks

    tb_display = student.textbook_version or "人教版"
    if tb_display.strip().startswith("{"):
        tb_map = parse_subject_textbooks(tb_display)
        is_en = bool(re.search(r"英语|英文|unit|word|单词", utterance, re.IGNORECASE))
        tb_display = tb_map.get("english" if is_en else "chinese") or "人教版"
    return (
        None,
        f"我还没找到{student.grade}年级{tb_display}这课的听写材料，请家长补充词表或先告诉我具体词语。",
    )


def get_active_dictation(
    db: Session,
    *,
    student_id: str,
    family_id: Optional[str] = None,
    now: Optional[datetime] = None,
    target_day: Optional[date] = None,
    tz_offset_min: Optional[int] = None,
) -> Optional[DictationSession]:
    sess = db.scalar(
        select(DictationSession)
        .where(
            DictationSession.student_id == student_id,
            DictationSession.status == "in_progress",
        )
        .order_by(DictationSession.created_at.desc())
    )
    if sess is None:
        return None
    zone = family_zone(db, family_id or sess.family_id, tz_offset_min)
    day = target_day or local_day(now or utcnow(), zone)
    if local_day(sess.created_at, zone) != day:
        return None
    return sess


def get_pending_dictation(
    db: Session,
    *,
    student_id: str,
    family_id: Optional[str] = None,
    now: Optional[datetime] = None,
    target_day: Optional[date] = None,
    tz_offset_min: Optional[int] = None,
) -> Optional[DictationSession]:
    """Return the active dictation shown in the student's pending tasks."""
    if not skill_enabled(db, student_id, "voice-dictation"):
        return None
    return get_active_dictation(
        db,
        student_id=student_id,
        family_id=family_id,
        now=now,
        target_day=target_day,
        tz_offset_min=tz_offset_min,
    )


def handle_dictation_voice_command(
    db: Session,
    *,
    session_id: str,
    utterance: str,
) -> Optional[DictationPromptOut]:
    """Pure voice control during active dictation: '再读一遍', '下一个/写好了', '跳过', '上一个'."""
    text = (utterance or "").strip()
    commands = {
        "repeat": ("再读", "重读", "再说一遍", "没听清", "慢一点"),
        "prev": ("上一个", "前一个", "刚才那个"),
        "skip": ("跳过", "不会写", "先空着"),
        "next": ("下一个", "下一词", "写好了", "好了", "继续"),
    }
    for action, phrases in commands.items():
        if any(k in text for k in phrases):
            sess = db.get(DictationSession, session_id)
            if not sess or not skill_enabled(db, sess.student_id, "voice-dictation"):
                return None
            if sess.received_at is None:
                sess.received_at = utcnow()
            return dictation_action(db, session_id=session_id, action=action)
    return None


def _format_word_prompt(sess: DictationSession, word_row: DictationWord, total: int) -> DictationPromptOut:
    idx = word_row.order_index
    if sess.subject == "语文":
        spoken = f"第 {idx + 1} 个词：{word_row.word}。"
        if word_row.hint_or_meaning:
            spoken += f"{word_row.hint_or_meaning}。"
    else:
        spoken = f"第 {idx + 1} 个单词：{word_row.word}。"
        if word_row.hint_or_meaning:
            spoken += f"意思是{word_row.hint_or_meaning}。"
    return DictationPromptOut(
        session_id=sess.id,
        status="in_progress",
        index=idx,
        total=total,
        spoken_text=spoken,
        screen_text=f"正在听写 · 第 {idx + 1} / {total} 词",
        reveal_words=[],
    )


def dictation_action(
    db: Session,
    *,
    session_id: str,
    action: Literal["current", "repeat", "next", "prev", "skip"],
) -> DictationPromptOut:
    sess = db.get(DictationSession, session_id)
    if sess is None:
        raise ValueError("dictation_session_not_found")
    if sess.status != "in_progress":
        raise ValueError("当前听写已结束")
    words = sess.words
    total = len(words)

    if action == "repeat":
        cur = words[sess.current_index]
        cur.repeat_count += 1
        db.commit()
        return _format_word_prompt(sess, cur, total)

    if action == "prev":
        sess.current_index = max(0, sess.current_index - 1)
        sess.status = "in_progress"
        db.commit()
        return _format_word_prompt(sess, words[sess.current_index], total)

    if action == "skip":
        words[sess.current_index].skipped = True

    if action in ("next", "skip"):
        if sess.current_index + 1 >= total:
            sess.status = "self_check"
            db.commit()
            return DictationPromptOut(
                session_id=sess.id,
                status="self_check",
                index=total - 1,
                total=total,
                spoken_text=f"全部 {total} 个词报完啦！请核对课本后说「全部正确」或「错词是……」，也可以请家长在技能页核对。",
                screen_text="听写完成 · 核对错词",
                reveal_words=[
                    {"word": w.word, "hint": w.hint_or_meaning, "skipped": str(w.skipped)}
                    for w in words
                ],
            )
        sess.current_index += 1
        db.commit()

    return _format_word_prompt(sess, words[sess.current_index], total)


def complete_dictation_self_check(
    db: Session,
    *,
    session_id: str,
    missed_words: list[str],
    now: Optional[datetime] = None,
) -> tuple[DictationSession, list[ReviewItem]]:
    now = now or utcnow()
    sess = db.get(DictationSession, session_id)
    if sess is None:
        raise ValueError("dictation_session_not_found")

    missed_set = {w.strip() for w in missed_words if w.strip()}
    if sess.status == "completed":
        return sess, []
    if missed_set.difference(w.word for w in sess.words):
        raise ValueError("错词须来自本次听写")
    completed = db.execute(update(DictationSession).where(
        DictationSession.id == session_id, DictationSession.status == "self_check"
    ).values(status="completed", completed_at=now))
    if not completed.rowcount:
        db.rollback()
        db.refresh(sess)
        if sess.status == "completed":
            return sess, []
        raise ValueError("请先完成本次报词")
    to_review: list[str] = []
    for row in sess.words:
        if row.word in missed_set or row.skipped:
            row.self_check_correct = False
            to_review.append(row.word)
        else:
            row.self_check_correct = True

    sess.status = "completed"
    db.add(
        LearningEvent(
            id=f"ev_{uuid.uuid4().hex[:12]}",
            family_id=sess.family_id,
            student_id=sess.student_id,
            topic_id=f"dictation_{sess.subject}",
            event_type="dictation_completed",
            summary=f"完成{sess.title}（共 {len(sess.words)} 词，待巩固 {len(to_review)} 词）",
            expires_at=now + timedelta(days=30),
        )
    )

    queued: list[ReviewItem] = []
    for w in to_review:
        item = ReviewItem(
            id=f"rev_{uuid.uuid4().hex[:12]}",
            family_id=sess.family_id,
            student_id=sess.student_id,
            topic_id=f"dictation_{sess.subject}",
            problem_id=f"dictation_word:{w}",
            method_note=f"听写巩固：{w}",
            due_at=now + timedelta(days=1),
            status="scheduled",
        )
        db.add(item)
        queued.append(item)

    db.commit()
    db.refresh(sess)
    return sess, queued


def voice_self_check(db: Session, student_id: str, utterance: str) -> Optional[str]:
    if not skill_enabled(db, student_id, "voice-dictation"):
        return None
    text = utterance.strip().rstrip("。！!")
    all_correct = text in ("全部正确", "全对", "都写对了")
    match = re.fullmatch(r"(?:我的)?错词(?:是|有|为)[：: ]*(.+)", text)
    if not all_correct and not match:
        return None
    session = db.scalar(select(DictationSession).where(
        DictationSession.student_id == student_id, DictationSession.status == "self_check"
    ).order_by(DictationSession.created_at.desc()))
    if not session:
        return None
    words = re.split(r"[、，,和\s]+", match.group(1)) if match else []
    try:
        _, queued = complete_dictation_self_check(db, session_id=session.id, missed_words=words)
    except ValueError as exc:
        return str(exc)
    return f"听写已核对。明天巩固 {len(queued)} 个词。"
