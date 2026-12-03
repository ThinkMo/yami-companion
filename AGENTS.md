# AGENTS.md — Yami Learning Companion

This file tells AI coding agents (WorkBuddy, Antigravity, Codex, Claude Code, Cursor, etc.) how to deploy, configure, and run this repository with minimal friction.

## 1. One-Command Local Demo (Windows / Linux / macOS, Zero Docker)

When the user asks to preview or run a local demo of this repository:

```bash
python yami.py demo
```

This single cross-platform command (pure Python stdlib, Python 3.9+):
1. Creates `.venv` and installs lightweight dependencies (SQLite + in-memory Graphiti, no Docker required).
2. Copies `.env.example` to `.env` if missing.
3. Starts the FastAPI Guardian Web & API on `http://127.0.0.1:8000` (and `0.0.0.0:8000` for LAN devices).
4. Seeds demo family data and prints the clickable Guardian Web URL: `http://127.0.0.1:8000/guardian`.

## 2. WorkBuddy Local Mode + Tencent Cloud Free-Tier Setup (Recommended for New Families)

When the user wants to deploy Yami locally via **WorkBuddy** and try full voice + vision + homework features for free:
1. Follow [skills/yami-tencent-setup/SKILL.md](./skills/yami-tencent-setup/SKILL.md) to guide the user through activating **Tencent Cloud free trial quotas** (1M free Hunyuan LLM/Vision tokens + monthly free ASR + free TTS characters) and writing `.env`.
2. Run:

```bash
python yami.py workbuddy
```

This generates `.workbuddy/mcp.json` pointing to `.venv/bin/python -m backend.mcp_server` (12 MCP tools covering homework, timetable, routines, unit exams, dictations, teacher praise, camera capture, and migration) and launches `yami-api` + `yami-worker`.
3. Use [skills/yami-workbuddy/SKILL.md](./skills/yami-workbuddy/SKILL.md) for daily parent workflows via MCP.

## 3. Daily Use & Cloud SaaS Mode

- **Local WorkBuddy / Self-Hosted**: `YAMI_BACKEND_PROFILE=workbuddy` with Tencent Hunyuan (`YAMI_HUNYUAN_API_KEY`) + Tencent ASR/TTS (`YAMI_TENCENT_SECRET_ID` / `YAMI_TENCENT_SECRET_KEY`), or Volcengine Doubao (`YAMI_ARK_API_KEY`) / DeepSeek (`YAMI_DEEPSEEK_API_KEY`). Run `python yami.py start` or `./scripts/yami_up.sh start`.
- **Bidirectional Local ⇄ SaaS Family Migration**:
  - Export: `python yami.py export --family fam_a -o yami-family.json` (or Guardian Web → 设置 → 导出家庭迁移包)
  - Import: `python yami.py import yami-family.json --family <target_family_id>` (or Guardian Web → 设置 → 导入家庭迁移包)

## 4. Tests & Firmware

```bash
python yami.py test
./scripts/flash_mosaico.sh
```
