from __future__ import annotations

from typing import Any

from backend.config import settings
from backend.providers.base import BackendProfile, CapabilityManifest, LLMProvider, VoiceProvider
from backend.providers.llm import OpenAICompatLLMProvider, SaaSLLMProvider, TencentHunyuanLLMProvider
from backend.providers.voice import CloudVoiceProvider, LocalVoiceProvider


def resolve_backend_profile() -> BackendProfile:
    raw = (settings.backend_profile or "auto").strip().lower()
    if raw == "workbuddy":
        return "workbuddy"
    if raw == "saas":
        return "saas"
    # Auto detection: explicit WorkBuddy gateway or SQLite with no cloud keys -> workbuddy;
    # otherwise (PostgreSQL or cloud LLM keys present) -> saas.
    has_cloud_llm = bool(
        settings.volc_plan_api_key
        or settings.tencent_plan_api_key
        or settings.ark_api_key
        or settings.deepseek_api_key
    )
    if settings.workbuddy_base_url.strip():
        return "workbuddy"
    if has_cloud_llm or not settings.database_url.startswith("sqlite"):
        return "saas"
    return "workbuddy"


def get_llm_provider() -> LLMProvider:
    if resolve_backend_profile() == "workbuddy":
        if settings.hunyuan_api_key.strip():
            return TencentHunyuanLLMProvider()
        return OpenAICompatLLMProvider()
    if settings.hunyuan_api_key.strip() and not (
        settings.volc_plan_api_key or settings.tencent_plan_api_key or settings.ark_api_key or settings.deepseek_api_key
    ):
        return TencentHunyuanLLMProvider()
    return SaaSLLMProvider()


def get_voice_provider() -> VoiceProvider:
    if resolve_backend_profile() == "workbuddy" and not (settings.tencent_secret_id and settings.tencent_secret_key):
        return LocalVoiceProvider()
    return CloudVoiceProvider()


def get_capabilities() -> dict[str, Any]:
    profile = resolve_backend_profile()
    llm = get_llm_provider()
    voice = get_voice_provider()
    available: list[str] = []
    if settings.hunyuan_api_key.strip():
        available.append("tencent_hunyuan")
    if settings.workbuddy_base_url.strip():
        available.append("workbuddy")
    if settings.volc_plan_api_key:
        available.append("volc_plan")
    if settings.tencent_plan_api_key:
        available.append("tencent_plan")
    if settings.ark_api_key:
        available.append("doubao_seed")
    if settings.deepseek_api_key:
        available.append("deepseek")

    manifest = CapabilityManifest(
        profile=profile,
        requires_local_pc=(profile == "workbuddy"),
        llm_provider=llm.name,
        llm_configured=llm.is_configured(),
        voice_provider=voice.name,
        cloud_tts_enabled=bool(settings.tencent_secret_id and settings.tencent_secret_key),
        cloud_asr_enabled=bool(
            (settings.ark_api_key and settings.ark_audio_model)
            or (settings.tencent_secret_id and settings.tencent_secret_key)
        ),
        mcp_enabled=True,
        migration_supported=True,
        available_llm_backends=available,
    )
    return manifest.to_dict()
