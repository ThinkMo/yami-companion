---
name: yami-workbuddy
description: Operate Yami Learning Companion directly from WorkBuddy with zero extra LLM API keys. Parse blackboard homework photos, class notices, teacher praise, and dictation lists using WorkBuddy's built-in model and sync them to the child's ESP-Mosaico desk pet via Yami MCP tools.
---

# Yami Learning Companion × WorkBuddy Skill

Use this skill whenever the parent sends a blackboard photo, school notice screenshot, DingTalk/WeChat class message, dictation word list, or asks about their child's homework and growth progress in Yami.

## Local Backend & Tencent Cloud Free-Tier Setup

When the user is setting up Yami for the first time (no LLM/ASR keys in `.env` yet), follow `skills/yami-tencent-setup/SKILL.md` to guide them through activating Tencent Cloud's free trial quotas (1M free Hunyuan tokens + monthly free ASR + free TTS), writing `.env`, and running `python yami.py workbuddy`.

## Daily Parent Workflow via MCP

1. **Inspect students first** if `student_id` is unknown: call `yami_list_students`.
2. **Parse parent input with WorkBuddy's own model**:
   - Split multi-subject homework into separate `yami_add_assignment` calls (`数学` / `语文` / `英语` / `科学`).
   - Put school notices, signature requests, or items to bring tomorrow under `subject: "家校通知"`.
   - Record teacher praise or positive classroom notes via `yami_record_teacher_praise`.
   - When the parent asks for dictation or provides a word list, call `yami_create_dictation` with the extracted words.
   - To inspect the desk or a paper problem via Mosaico's camera, call `yami_capture_device_photo` and read the returned `image_path`.
3. **Never spoil homework answers**: when helping the child review or preview, give one small Socratic hint at a time instead of full solutions.
4. **Cloud SaaS Migration**: when the parent moves from their WorkBuddy-deployed local backend to hosted Yami SaaS (no home PC needed), call `yami_export_family_bundle` or run `python yami.py export` to migrate students, pet state, assignments, archives, growth records, and memories losslessly.
