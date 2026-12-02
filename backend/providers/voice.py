from __future__ import annotations

import math
import os
import platform
import shutil
import struct
import subprocess
import tempfile

from backend.adapters.tencent_tts import synthesize_tencent_http_pcm, transcribe_tencent_asr_pcm
from backend.config import settings


def _fallback_chime_pcm(sample_rate: int = 16000) -> bytes:
    """Warm two-note chime PCM fallback (16kHz 16-bit mono) when no TTS engine is available."""
    out = bytearray()
    for freq, dur_ms in ((523.25, 110), (659.25, 160)):
        n = int(sample_rate * dur_ms / 1000)
        for i in range(n):
            env = min(1.0, i / 120.0) * min(1.0, (n - i) / 240.0)
            sample = int(9500 * env * math.sin(2.0 * math.pi * freq * i / sample_rate))
            out.extend(struct.pack("<h", sample))
    return bytes(out)


def _macos_say_pcm(text: str) -> bytes:
    """Zero-key macOS local Chinese TTS -> 16kHz 16-bit mono PCM."""
    if not text.strip() or not shutil.which("say") or not shutil.which("afconvert"):
        return b""
    aiff_path = ""
    raw_path = ""
    try:
        with tempfile.NamedTemporaryFile(suffix=".aiff", delete=False) as f1:
            aiff_path = f1.name
        with tempfile.NamedTemporaryFile(suffix=".pcm", delete=False) as f2:
            raw_path = f2.name
        subprocess.run(
            ["say", "-v", "Tingting", "-r", "190", "-o", aiff_path, text],
            check=True,
            timeout=8,
        )
        subprocess.run(
            ["afconvert", "-f", "WAVE", "-d", "LEI16@16000", "-c", "1", aiff_path, raw_path],
            check=True,
            timeout=5,
        )
        with open(raw_path, "rb") as rf:
            wav = rf.read()
        data_idx = wav.find(b"data")
        return wav[data_idx + 8 :] if data_idx >= 0 else b""
    except Exception:
        return b""
    finally:
        for p in (aiff_path, raw_path):
            if p and os.path.exists(p):
                try:
                    os.remove(p)
                except OSError:
                    pass


def _edge_tts_pcm(text: str) -> bytes:
    """Optional zero-key neural Chinese TTS via `edge-tts` + `ffmpeg` (cross-platform)."""
    if not text.strip() or not shutil.which("edge-tts") or not shutil.which("ffmpeg"):
        return b""
    mp3_path = ""
    pcm_path = ""
    try:
        with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as f1:
            mp3_path = f1.name
        with tempfile.NamedTemporaryFile(suffix=".pcm", delete=False) as f2:
            pcm_path = f2.name
        subprocess.run(
            ["edge-tts", "--voice", "zh-CN-XiaoxiaoNeural", "--text", text, "--write-media", mp3_path],
            check=True,
            timeout=10,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        subprocess.run(
            ["ffmpeg", "-y", "-i", mp3_path, "-ar", "16000", "-ac", "1", "-f", "s16le", pcm_path],
            check=True,
            timeout=8,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        with open(pcm_path, "rb") as rf:
            return rf.read()
    except Exception:
        return b""
    finally:
        for p in (mp3_path, pcm_path):
            if p and os.path.exists(p):
                try:
                    os.remove(p)
                except OSError:
                    pass


def _windows_sapi_pcm(text: str) -> bytes:
    """Zero-key Windows built-in SAPI TTS via PowerShell -> 16kHz 16-bit mono PCM."""
    if not text.strip() or platform.system() != "Windows":
        return b""
    ps = shutil.which("powershell") or shutil.which("pwsh")
    if not ps:
        return b""
    wav_path = ""
    try:
        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as f1:
            wav_path = f1.name
        safe_text = text.replace("'", "''")
        cmd = (
            "Add-Type -AssemblyName System.Speech; "
            "$s = New-Object System.Speech.Synthesis.SpeechSynthesizer; "
            "$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo("
            "16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, "
            "[System.Speech.AudioFormat.AudioChannel]::Mono); "
            f"$s.SetOutputToWaveFile('{wav_path}', $fmt); "
            f"$s.Speak('{safe_text}'); $s.Dispose();"
        )
        subprocess.run([ps, "-NoProfile", "-Command", cmd], check=True, timeout=10)
        with open(wav_path, "rb") as rf:
            wav = rf.read()
        data_idx = wav.find(b"data")
        return wav[data_idx + 8 :] if data_idx >= 0 else b""
    except Exception:
        return b""
    finally:
        if wav_path and os.path.exists(wav_path):
            try:
                os.remove(wav_path)
            except OSError:
                pass


class LocalVoiceProvider:
    """Zero-cloud-key voice provider for WorkBuddy / local desktop deployments."""

    name = "local"

    def transcribe_pcm(self, pcm_16k_mono: bytes) -> str:
        # Local deployments can still opportunistically use configured cloud ASR if keys exist.
        if settings.tencent_secret_id and settings.tencent_secret_key:
            try:
                return transcribe_tencent_asr_pcm(
                    pcm_bytes=pcm_16k_mono,
                    secret_id=settings.tencent_secret_id,
                    secret_key=settings.tencent_secret_key,
                ).strip()
            except Exception:
                return ""
        return ""

    def synthesize_pcm(self, text: str) -> tuple[bytes, str]:
        pcm = _macos_say_pcm(text)
        if pcm:
            return pcm, "macos_tingting_tts"
        pcm = _edge_tts_pcm(text)
        if pcm:
            return pcm, "edge_tts"
        pcm = _windows_sapi_pcm(text)
        if pcm:
            return pcm, "windows_sapi_tts"
        return _fallback_chime_pcm(16000), "local_chime"


class CloudVoiceProvider:
    """Cloud voice provider for SaaS deployments with graceful local fallback."""

    name = "cloud"

    def __init__(self) -> None:
        self._local = LocalVoiceProvider()

    def transcribe_pcm(self, pcm_16k_mono: bytes) -> str:
        if settings.tencent_secret_id and settings.tencent_secret_key:
            try:
                return transcribe_tencent_asr_pcm(
                    pcm_bytes=pcm_16k_mono,
                    secret_id=settings.tencent_secret_id,
                    secret_key=settings.tencent_secret_key,
                ).strip()
            except Exception:
                pass
        return ""

    def synthesize_pcm(self, text: str) -> tuple[bytes, str]:
        if settings.tencent_secret_id and settings.tencent_secret_key:
            try:
                pcm = synthesize_tencent_http_pcm(
                    text=text,
                    secret_id=settings.tencent_secret_id,
                    secret_key=settings.tencent_secret_key,
                    voice_type=settings.tencent_tts_voice_type,
                    speed=0.0,
                )
                if pcm:
                    return pcm, "tencent_tts"
            except Exception:
                pass
        return self._local.synthesize_pcm(text)
