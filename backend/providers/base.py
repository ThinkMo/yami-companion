from __future__ import annotations

from dataclasses import asdict, dataclass, field
from typing import Any, Literal, Optional, Protocol

BackendProfile = Literal["workbuddy", "saas"]


@dataclass
class CapabilityManifest:
    """Runtime capability declaration consumed by Guardian Web, CLI, and hardware clients."""

    profile: BackendProfile
    requires_local_pc: bool
    llm_provider: str
    llm_configured: bool
    voice_provider: str
    cloud_tts_enabled: bool
    cloud_asr_enabled: bool
    mcp_enabled: bool = True
    migration_supported: bool = True
    available_llm_backends: list[str] = field(default_factory=list)

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)


class LLMProvider(Protocol):
    name: str

    def is_configured(self) -> bool: ...

    def chat_completion(
        self,
        messages: list[dict[str, Any]],
        *,
        max_tokens: int = 512,
        temperature: float = 0.2,
        timeout: int = 20,
    ) -> tuple[str, str]: ...

    def vision_analyze(
        self,
        image_bytes: bytes,
        mime_type: str,
        system_prompt: str,
        user_prompt: str,
        *,
        max_tokens: int = 512,
        timeout: int = 22,
    ) -> tuple[str, str]: ...


class VoiceProvider(Protocol):
    name: str

    def transcribe_pcm(self, pcm_16k_mono: bytes) -> str: ...

    def synthesize_pcm(self, text: str) -> tuple[bytes, str]: ...
