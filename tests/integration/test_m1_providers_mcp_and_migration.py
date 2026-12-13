from __future__ import annotations

import json
from datetime import datetime, timedelta, timezone
from sqlalchemy import select

from backend.config import settings
from backend.mcp_server import handle_jsonrpc_message
from backend.models import (
    Assignment,
    DailyHomeworkArchive,
    Family,
    GrowthRecord,
    LearnerMemory,
    MemoryOutbox,
    PetProfile,
    Student,
)
from backend.providers import get_capabilities, get_llm_provider, get_voice_provider, resolve_backend_profile
from backend.services.migration import export_family_bundle, import_family_bundle


def test_dual_backend_profile_capabilities_and_providers(client, monkeypatch):
    # 1. Explicit WorkBuddy profile (local PC, zero extra cloud keys)
    monkeypatch.setattr(settings, "backend_profile", "workbuddy", raising=False)
    monkeypatch.setattr(settings, "workbuddy_base_url", "http://127.0.0.1:8787/v1", raising=False)
    monkeypatch.setattr(settings, "workbuddy_model", "workbuddy-auto", raising=False)
    monkeypatch.setattr(settings, "hunyuan_api_key", "", raising=False)
    monkeypatch.setattr(settings, "tencent_secret_id", "", raising=False)
    monkeypatch.setattr(settings, "tencent_secret_key", "", raising=False)
    monkeypatch.setattr(settings, "ark_api_key", "", raising=False)
    monkeypatch.setattr(settings, "deepseek_api_key", "", raising=False)

    assert resolve_backend_profile() == "workbuddy"
    assert get_llm_provider().name == "workbuddy"
    assert get_llm_provider().is_configured() is True
    assert get_voice_provider().name == "local"

    resp = client.get("/v1/capabilities")
    assert resp.status_code == 200
    cap = resp.json()
    assert cap["profile"] == "workbuddy"
    assert cap["requires_local_pc"] is True
    assert cap["llm_provider"] == "workbuddy"
    assert cap["llm_configured"] is True
    assert cap["mcp_enabled"] is True
    assert cap["migration_supported"] is True

    # 2. Explicit SaaS profile (cloud hosted, no local PC required)
    monkeypatch.setattr(settings, "backend_profile", "saas", raising=False)
    monkeypatch.setattr(settings, "ark_api_key", "test-ark-key", raising=False)

    assert resolve_backend_profile() == "saas"
    assert get_llm_provider().name == "saas"
    assert get_voice_provider().name == "cloud"
    cap_saas = get_capabilities()
    assert cap_saas["profile"] == "saas"
    assert cap_saas["requires_local_pc"] is False
    assert "doubao_seed" in cap_saas["available_llm_backends"]


def test_workbuddy_mcp_server_zero_key_workflow(client, db_session, monkeypatch):
    monkeypatch.setattr(settings, "demo_mode", True, raising=False)
    client.post("/v1/guardian/dev/seed-demo").raise_for_status()

    # 1. MCP initialize & tools/list
    init_resp = handle_jsonrpc_message(db_session, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
    assert init_resp["result"]["serverInfo"]["name"] == "yami-companion"

    list_resp = handle_jsonrpc_message(db_session, {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
    tool_names = {t["name"] for t in list_resp["result"]["tools"]}
    assert {
        "yami_list_students",
        "yami_add_assignment",
        "yami_record_teacher_praise",
        "yami_create_dictation",
        "yami_get_today_overview",
        "yami_export_family_bundle",
    }.issubset(tool_names)

    # 2. Add assignment via WorkBuddy MCP (no external LLM key required)
    add_resp = handle_jsonrpc_message(
        db_session,
        {
            "jsonrpc": "2.0",
            "id": 3,
            "method": "tools/call",
            "params": {
                "name": "yami_add_assignment",
                "arguments": {
                    "family_id": "fam_a",
                    "student_id": "stu_he",
                    "subject": "数学",
                    "content": "练习册第 28 页 1-5 题",
                    "submission_mode": "paper_next_day",
                },
            },
        },
    )
    assert add_resp["result"]["isError"] is False
    add_payload = json.loads(add_resp["result"]["content"][0]["text"])
    assert add_payload["created"] is True

    # 3. Create dictation via WorkBuddy MCP
    dict_resp = handle_jsonrpc_message(
        db_session,
        {
            "jsonrpc": "2.0",
            "id": 4,
            "method": "tools/call",
            "params": {
                "name": "yami_create_dictation",
                "arguments": {
                    "family_id": "fam_a",
                    "student_id": "stu_he",
                    "title": "第 4 课生词听写",
                    "subject": "语文",
                    "words": ["清晨", "操场", "鲜艳"],
                },
            },
        },
    )
    assert dict_resp["result"]["isError"] is False
    dict_payload = json.loads(dict_resp["result"]["content"][0]["text"])
    assert dict_payload["created"] is True
    assert dict_payload["word_count"] == 3


def test_bidirectional_family_migration_export_import_and_idempotency(client, db_session):
    # Register source family (simulating local WorkBuddy family)
    src_reg = client.post(
        "/v1/auth/register",
        json={"account": "local_wb_parent", "password": "testing-only", "first_student_name": "小禾"},
    ).json()
    src_headers = {"Authorization": "Bearer " + src_reg["access_token"]}
    src_fid = src_reg["family"]["id"]
    src_sid = src_reg["default_student"]["id"]

    # Seed rich family state: pet coins, archive, assignment, praise, memory, and a secret that MUST NOT export
    src_fam = db_session.get(Family, src_fid)
    src_fam.dingtalk_app_secret = "TOP_SECRET_DO_NOT_EXPORT"
    now = datetime.now(timezone.utc)
    db_session.add_all(
        [
            PetProfile(
                student_id=src_sid,
                family_id=src_fid,
                species="beetle",
                breed="sakura_fox",
                pet_name="桃桃",
                habitat_lv=3,
                coins=160,
            ),
            Assignment(
                id="asg_src_1",
                family_id=src_fid,
                student_id=src_sid,
                source_conversation_id="conv_src",
                source_message_id="msg_src_1",
                sender_id="teacher_1",
                subject="英语",
                content="背诵 Unit 4 对话",
                published_at=now,
                expires_at=now + timedelta(days=7),
            ),
            DailyHomeworkArchive(
                student_id=src_sid,
                study_day="2026-11-28",
                total=3,
                completed=3,
            ),
            GrowthRecord(
                id="gr_src_1",
                family_id=src_fid,
                student_id=src_sid,
                category="teacher_praise",
                title="书写工整",
                content="语文老师表扬听写全对",
                evidence="课堂反馈",
                verified=True,
            ),
            LearnerMemory(
                id="mem_src_1",
                family_id=src_fid,
                student_id=src_sid,
                kind="preference",
                summary="喜欢先写数学再背英语",
                active=True,
            ),
        ]
    )
    db_session.commit()

    # Export via Guardian API
    exp_resp = client.get("/v1/guardian/family/export", headers=src_headers)
    assert exp_resp.status_code == 200
    bundle = exp_resp.json()
    assert bundle["schema_version"] == 1
    assert "TOP_SECRET_DO_NOT_EXPORT" not in json.dumps(bundle)
    assert len(bundle["assignments"]) == 1
    assert len(bundle["pets"]) == 1 and bundle["pets"][0]["coins"] == 160

    # Register target family (simulating Cloud SaaS family) and import bundle twice (idempotent!)
    dst_reg = client.post(
        "/v1/auth/register",
        json={"account": "cloud_saas_parent", "password": "testing-only", "first_student_name": "小禾"},
    ).json()
    dst_headers = {"Authorization": "Bearer " + dst_reg["access_token"]}
    dst_fid = dst_reg["family"]["id"]

    imp1 = client.post("/v1/guardian/family/import", headers=dst_headers, json=bundle)
    assert imp1.status_code == 200
    assert imp1.json()["counts"]["assignments"] == 1
    assert imp1.json()["counts"]["learner_memories"] == 1
    assert imp1.json()["counts"]["daily_homework_archives"] == 1

    # Re-importing the same bundle is idempotent (0 duplicates)
    imp2 = client.post("/v1/guardian/family/import", headers=dst_headers, json=bundle)
    assert imp2.status_code == 200
    assert imp2.json()["counts"]["assignments"] == 0
    assert imp2.json()["counts"]["learner_memories"] == 0

    # Emulate a target that imported the assignment before stable IDs existed.
    from backend.services.migration import _scoped_id
    dst_asg = db_session.scalar(select(Assignment).where(Assignment.family_id == dst_fid))
    dst_asg.id = _scoped_id("asg", dst_fid, bundle["bundle_id"], "asg_src_1")
    dst_asg.source_message_id = f"mig_{dst_asg.id}"
    db_session.commit()

    # A new export of the same source creates a new bundle, not new records.
    newer_bundle = client.get("/v1/guardian/family/export", headers=src_headers).json()
    assert newer_bundle["bundle_id"] != bundle["bundle_id"]
    imp3 = client.post("/v1/guardian/family/import", headers=dst_headers, json=newer_bundle)
    assert imp3.status_code == 200
    assert imp3.json()["counts"]["assignments"] == 0
    assert imp3.json()["counts"]["learner_memories"] == 0
    assert imp3.json()["counts"]["growth_records"] == 0

    # Verify target pet, archive, and MemoryOutbox for Graphiti rebuild
    dst_pet = db_session.scalar(select(PetProfile).where(PetProfile.family_id == dst_fid))
    assert dst_pet is not None and dst_pet.breed == "sakura_fox" and dst_pet.coins == 160
    dst_sid = dst_reg["default_student"]["id"]
    outbox = list(db_session.scalars(select(MemoryOutbox).where(MemoryOutbox.student_id == dst_sid)))
    assert len(outbox) == 1 and outbox[0].op == "upsert"


def test_guardian_web_has_no_overseas_cdn_dependencies(client):
    import re
    from pathlib import Path

    html = client.get("/guardian").text
    assert "fonts.googleapis.com" not in html
    assert "esm.run" not in html
    assert "unpkg.com" not in html
    assets = re.findall(r'/guardian/assets/[^"\']+', html)
    assert len(assets) >= 2
    assets_dir = Path(__file__).resolve().parents[2] / "apps/guardian/dist/assets"
    asset_paths = set(assets) | {f"/guardian/assets/{path.name}" for path in assets_dir.glob("*.js")}
    bundle_text = html + "\n".join(client.get(path).raise_for_status().text for path in sorted(asset_paths))
    assert "fonts.googleapis.com" not in bundle_text
    assert "esm.run" not in bundle_text
    assert "unpkg.com" not in bundle_text
    assert "/v1/capabilities" in bundle_text
    assert "/v1/guardian/family/export" in bundle_text
    assert "/v1/guardian/family/import" in bundle_text


def test_tencent_hunyuan_free_tier_workbuddy_profile(client, monkeypatch):
    monkeypatch.setattr(settings, "backend_profile", "workbuddy", raising=False)
    monkeypatch.setattr(settings, "hunyuan_api_key", "sk-hy-free-1m-test", raising=False)
    monkeypatch.setattr(settings, "tencent_secret_id", "AKID_TEST", raising=False)
    monkeypatch.setattr(settings, "tencent_secret_key", "SECRET_TEST", raising=False)
    monkeypatch.setattr(settings, "ark_api_key", "", raising=False)
    monkeypatch.setattr(settings, "deepseek_api_key", "", raising=False)

    assert resolve_backend_profile() == "workbuddy"
    llm = get_llm_provider()
    assert llm.name == "tencent_hunyuan"
    assert llm.is_configured() is True
    assert get_voice_provider().name == "cloud"

    cap = client.get("/v1/capabilities").json()
    assert cap["profile"] == "workbuddy"
    assert cap["llm_provider"] == "tencent_hunyuan"
    assert cap["llm_configured"] is True
    assert cap["cloud_asr_enabled"] is True
    assert cap["cloud_tts_enabled"] is True
    assert "tencent_hunyuan" in cap["available_llm_backends"]
