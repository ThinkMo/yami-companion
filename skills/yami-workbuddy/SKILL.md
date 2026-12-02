---
name: yami-workbuddy
description: Operate Yami Learning Companion directly from WorkBuddy with zero extra LLM API keys. Parse blackboard homework photos, class notices, teacher praise, and dictation lists using WorkBuddy's built-in model and sync them to the child's ESP-Mosaico desk pet via Yami MCP tools.
---

# Yami Learning Companion × WorkBuddy Skill

Use this skill whenever the parent sends a blackboard photo, school notice screenshot, DingTalk/WeChat class message, dictation word list, or asks about their child's homework and growth progress in Yami.

## Zero-Extra-Key Workflow

1. **Inspect students first** if `student_id` is unknown: call `yami_list_students`.
2. **Parse parent input with WorkBuddy's own model** (do NOT ask the user to configure Doubao/DeepSeek keys):
   - Split multi-subject homework into separate `yami_add_assignment` calls (`数学` / `语文` / `英语` / `科学`).
   - Put school notices, signature requests, or items to bring tomorrow under `subject: "家校通知"`.
   - Record teacher praise or positive classroom notes via `yami_record_teacher_praise`.
   - When the parent asks for dictation or provides a word list, call `yami_create_dictation` with the extracted words.
3. **Never spoil homework answers**: when helping the child review or preview, give one small Socratic hint at a time instead of full solutions.
4. **Cloud SaaS Migration**: if the parent wants to move from local WorkBuddy to a hosted Yami SaaS account (or back up family data), call `yami_export_family_bundle` or run `python yami.py export`.
