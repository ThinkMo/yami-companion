from __future__ import annotations

import base64
import json
from typing import Any, Optional
import urllib.request

from backend.config import settings


def _post_openai_chat(
    *,
    base_url: str,
    api_key: str,
    model: str,
    messages: list[dict[str, Any]],
    max_tokens: int = 512,
    temperature: float = 0.2,
    timeout: int = 20,
) -> str:
    url = f"{base_url.rstrip('/')}/chat/completions"
    payload = {
        "model": model,
        "messages": messages,
        "max_tokens": max_tokens,
        "temperature": temperature,
    }
    headers = {"Content-Type": "application/json"}
    if api_key:
        headers["Authorization"] = f"Bearer {api_key}"
    req = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers=headers,
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        data = json.loads(resp.read().decode("utf-8"))
    return str(((data.get("choices") or [{}])[0].get("message") or {}).get("content") or "").strip()


class OpenAICompatLLMProvider:
    """OpenAI-compatible LLM provider for WorkBuddy local gateway, Octop, or Ollama."""

    def __init__(
        self,
        *,
        name: str = "workbuddy",
        base_url: Optional[str] = None,
        api_key: Optional[str] = None,
        model: Optional[str] = None,
    ) -> None:
        self.name = name
        self._base_url = base_url
        self._api_key = api_key
        self._model = model

    @property
    def base_url(self) -> str:
        return (self._base_url if self._base_url is not None else settings.workbuddy_base_url).strip()

    @property
    def api_key(self) -> str:
        raw = self._api_key if self._api_key is not None else settings.workbuddy_api_key
        return raw.strip() or "workbuddy-local"

    @property
    def model(self) -> str:
        raw = self._model if self._model is not None else settings.workbuddy_model
        return raw.strip() or "auto"

    def is_configured(self) -> bool:
        return bool(self.base_url)

    def chat_completion(
        self,
        messages: list[dict[str, Any]],
        *,
        max_tokens: int = 512,
        temperature: float = 0.2,
        timeout: int = 20,
    ) -> tuple[str, str]:
        if not self.is_configured():
            raise RuntimeError("workbuddy_base_url_not_configured")
        text = _post_openai_chat(
            base_url=self.base_url,
            api_key=self.api_key,
            model=self.model,
            messages=messages,
            max_tokens=max_tokens,
            temperature=temperature,
            timeout=timeout,
        )
        return text, f"{self.name}:{self.model}"

    def vision_analyze(
        self,
        image_bytes: bytes,
        mime_type: str,
        system_prompt: str,
        user_prompt: str,
        *,
        max_tokens: int = 512,
        timeout: int = 22,
    ) -> tuple[str, str]:
        if not self.is_configured():
            raise RuntimeError("workbuddy_base_url_not_configured")
        b64 = base64.b64encode(image_bytes).decode("ascii")
        messages = [
            {"role": "system", "content": system_prompt},
            {
                "role": "user",
                "content": [
                    {"type": "image_url", "image_url": {"url": f"data:{mime_type};base64,{b64}"}},
                    {"type": "text", "text": user_prompt},
                ],
            },
        ]
        return self.chat_completion(messages, max_tokens=max_tokens, timeout=timeout)


class TencentHunyuanLLMProvider(OpenAICompatLLMProvider):
    """Tencent Cloud Hunyuan OpenAI-compatible LLM & Vision provider (1M free tokens for new users)."""

    def __init__(self) -> None:
        super().__init__(name="tencent_hunyuan")

    @property
    def base_url(self) -> str:
        return (settings.hunyuan_base_url or "https://api.hunyuan.cloud.tencent.com/v1").strip()

    @property
    def api_key(self) -> str:
        return (settings.hunyuan_api_key or "").strip()

    @property
    def model(self) -> str:
        return (settings.hunyuan_model or "hunyuan-turbos-latest").strip()

    @property
    def vision_model(self) -> str:
        return (settings.hunyuan_vision_model or "hunyuan-turbos-vision").strip()

    def is_configured(self) -> bool:
        return bool(self.api_key)

    def vision_analyze(
        self,
        image_bytes: bytes,
        mime_type: str,
        system_prompt: str,
        user_prompt: str,
        *,
        max_tokens: int = 512,
        timeout: int = 22,
    ) -> tuple[str, str]:
        if not self.is_configured():
            raise RuntimeError("hunyuan_api_key_not_configured")
        b64 = base64.b64encode(image_bytes).decode("ascii")
        messages = [
            {"role": "system", "content": system_prompt},
            {
                "role": "user",
                "content": [
                    {"type": "image_url", "image_url": {"url": f"data:{mime_type};base64,{b64}"}},
                    {"type": "text", "text": user_prompt},
                ],
            },
        ]
        text = _post_openai_chat(
            base_url=self.base_url,
            api_key=self.api_key,
            model=self.vision_model,
            messages=messages,
            max_tokens=max_tokens,
            temperature=0.2,
            timeout=timeout,
        )
        return text, f"{self.name}:{self.vision_model}"


class SaaSLLMProvider:
    """Multi-provider cloud LLM router for SaaS deployments (Hunyuan/Volc/Tencent/Doubao/DeepSeek)."""

    name = "saas"

    def is_configured(self) -> bool:
        return bool(
            settings.hunyuan_api_key
            or settings.volc_plan_api_key
            or settings.tencent_plan_api_key
            or settings.ark_api_key
            or settings.deepseek_api_key
        )

    def chat_completion(
        self,
        messages: list[dict[str, Any]],
        *,
        max_tokens: int = 512,
        temperature: float = 0.2,
        timeout: int = 20,
    ) -> tuple[str, str]:
        candidates = [
            ("volc_plan", settings.volc_plan_base_url, settings.volc_plan_api_key, settings.volc_plan_model),
            ("tencent_plan", settings.tencent_plan_base_url, settings.tencent_plan_api_key, settings.tencent_plan_model),
            ("deepseek", settings.deepseek_base_url, settings.deepseek_api_key, settings.deepseek_chat_model),
        ]
        last_exc: Optional[Exception] = None
        for label, base_url, api_key, model in candidates:
            if not api_key:
                continue
            try:
                text = _post_openai_chat(
                    base_url=base_url,
                    api_key=api_key,
                    model=model,
                    messages=messages,
                    max_tokens=max_tokens,
                    temperature=temperature,
                    timeout=timeout,
                )
                return text, f"{label}:{model}"
            except Exception as exc:
                last_exc = exc
        if last_exc is not None:
            raise last_exc
        raise RuntimeError("no_saas_llm_provider_configured")

    def vision_analyze(
        self,
        image_bytes: bytes,
        mime_type: str,
        system_prompt: str,
        user_prompt: str,
        *,
        max_tokens: int = 512,
        timeout: int = 22,
    ) -> tuple[str, str]:
        if not settings.ark_api_key:
            raise RuntimeError("ark_api_key_not_configured")
        b64 = base64.b64encode(image_bytes).decode("ascii")
        url = f"{settings.ark_base_url.rstrip('/')}/responses"
        payload = {
            "model": settings.ark_seed_model,
            "input": [
                {"role": "system", "content": system_prompt},
                {
                    "role": "user",
                    "content": [
                        {"type": "input_image", "image_url": f"data:{mime_type};base64,{b64}"},
                        {"type": "input_text", "text": user_prompt},
                    ],
                },
            ],
            "thinking": {"type": "disabled"},
            "max_output_tokens": max_tokens,
        }
        req = urllib.request.Request(
            url,
            data=json.dumps(payload).encode("utf-8"),
            headers={
                "Authorization": f"Bearer {settings.ark_api_key}",
                "Content-Type": "application/json",
            },
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        chunks: list[str] = []
        for item in data.get("output") or []:
            if item.get("type") == "message":
                for c in item.get("content") or []:
                    if c.get("type") == "output_text" and c.get("text"):
                        chunks.append(str(c["text"]))
        return "\n".join(chunks).strip(), f"doubao_seed:{settings.ark_seed_model}"
