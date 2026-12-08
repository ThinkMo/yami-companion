from __future__ import annotations

import io
import json
from pathlib import Path
import struct
import subprocess
import urllib.request
import wave

import pytest

from backend.adapters import tencent_tts


ROOT = Path(__file__).resolve().parents[2]
BIN_PATH = Path("/tmp/test_tc3_core")


def _compile_host_binary() -> Path:
    cmd = [
        "cc",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wshadow",
        "-Wvla",
        "-Wformat=2",
        "-Wmissing-prototypes",
        "-Wwrite-strings",
        "-DYAMI_HOST_TEST",
        f"-I{ROOT / 'firmware/yami/main'}",
        f"-I{ROOT / 'firmware/esp-mosaico-vibe/projects/yami/managed_components/espressif__cjson/cJSON'}",
        str(ROOT / "tests/firmware/test_tc3_core.c"),
        str(ROOT / "firmware/yami/main/yami_cloud_tc3_core.c"),
        str(ROOT / "firmware/yami/main/yami_cloud_tc3.c"),
        str(ROOT / "firmware/yami/main/yami_config.c"),
        str(ROOT / "firmware/esp-mosaico-vibe/projects/yami/managed_components/espressif__cjson/cJSON/cJSON.c"),
        "-lm",
        "-o",
        str(BIN_PATH),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    assert res.returncode == 0, f"Compile failed:\n{res.stderr}"
    return BIN_PATH


@pytest.fixture(scope="module")
def tc3_bin() -> Path:
    return _compile_host_binary()


def test_c_unit_suite_passes(tc3_bin: Path):
    res = subprocess.run([str(tc3_bin)], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    assert "ALL_TC3_TESTS_PASSED" in res.stdout


@pytest.mark.parametrize(
    "service,host,action,version,payload,ts",
    [
        (
            "tts",
            "tts.tencentcloudapi.com",
            "TextToVoice",
            "2019-08-23",
            {"Text": "你好芽米", "SessionId": "sess-1", "Volume": 8, "Speed": 0, "VoiceType": 101001},
            1700000000,
        ),
        (
            "asr",
            "asr.tencentcloudapi.com",
            "SentenceRecognition",
            "2019-06-14",
            {"EngSerViceType": "16k_zh", "SourceType": 1, "VoiceFormat": "wav", "Data": "AAAA", "DataLen": 44},
            1709164800,  # 2024-02-29 leap day UTC
        ),
        (
            "tts",
            "tts.tencentcloudapi.com",
            "TextToVoice",
            "2019-08-23",
            {"Text": "练习册第二十四页 第一题到第五题，比较 六分之一 和 八分之一"},
            1798761599,  # 2026-12-31T23:59:59Z
        ),
    ],
)
def test_tc3_authorization_parity(
    tc3_bin: Path,
    monkeypatch: pytest.MonkeyPatch,
    service: str,
    host: str,
    action: str,
    version: str,
    payload: dict,
    ts: int,
):
    captured: dict = {}

    class _FakeResp:
        def __enter__(self):
            return self

        def __exit__(self, *args):
            return False

        def read(self) -> bytes:
            return b'{"Response":{}}'

    def _fake_urlopen(req, timeout=12):
        captured["auth"] = req.get_header("Authorization")
        captured["body"] = req.data.decode("utf-8")
        return _FakeResp()

    monkeypatch.setattr(tencent_tts.time, "time", lambda: ts)
    monkeypatch.setattr(urllib.request, "urlopen", _fake_urlopen)

    tencent_tts._tc3_post(
        service=service,
        host=host,
        action=action,
        version=version,
        payload=payload,
        secret_id="AKID_PARITY_123",
        secret_key="SECRET_PARITY_XYZ",
    )

    res = subprocess.run(
        [
            str(tc3_bin),
            "--cli",
            "tc3-auth",
            service,
            host,
            action,
            str(ts),
            "AKID_PARITY_123",
            "SECRET_PARITY_XYZ",
        ],
        input=captured["body"].encode("utf-8"),
        capture_output=True,
    )
    assert res.returncode == 0, res.stderr.decode("utf-8", errors="replace")
    c_auth = res.stdout.decode("utf-8")
    assert c_auth == captured["auth"]


@pytest.mark.parametrize(
    "text,voice_type,session_id,ts",
    [
        ("你好芽米", 101001, "sess-plain", 1700000000),
        ("练习册第 24 页 1–5 题，比较 1/6 和 1/8", 101002, "sess-cn-norm", 1700000123),
        ("A/B test + special & chars=1!", 101001, "sess-url-enc", 1765161600),
    ],
)
def test_stream_ws_url_parity(tc3_bin: Path, text: str, voice_type: int, session_id: str, ts: int):
    adapter = tencent_tts.TencentTTSAdapter(
        app_id=1300000001,
        secret_id="AKID_DEMO",
        secret_key="SECRET_DEMO",
    )
    py_url = adapter.build_signed_ws_url(
        text=text,
        spec=tencent_tts.TTSSpec(voice_type=voice_type),
        session_id=session_id,
        timestamp=ts,
    )

    res = subprocess.run(
        [
            str(tc3_bin),
            "--cli",
            "ws-url",
            "1300000001",
            "AKID_DEMO",
            "SECRET_DEMO",
            str(voice_type),
            session_id,
            str(ts),
        ],
        input=text.encode("utf-8"),
        capture_output=True,
    )
    assert res.returncode == 0, res.stderr.decode("utf-8", errors="replace")
    c_url = res.stdout.decode("utf-8")
    assert c_url == py_url


@pytest.mark.parametrize(
    "text",
    [
        "",
        "1/6",
        "1-5题",
        "1–5 题",
        "1~5题",
        "第24页",
        "第 24 页",
        "第100页",
        "第0页",
        "0/10",
        "10/19",
        "20/99",
        "123/4",
        "1/234",
        "123-4题",
        "练习册第 24 页 1–5 题，比较 1/6 和 1/8",
    ],
)
def test_normalize_cn_tts_parity(tc3_bin: Path, text: str):
    py_norm = tencent_tts.normalize_for_chinese_tts(text)
    res = subprocess.run(
        [str(tc3_bin), "--cli", "normalize"],
        input=text.encode("utf-8"),
        capture_output=True,
    )
    assert res.returncode == 0, res.stderr.decode("utf-8", errors="replace")
    assert res.stdout.decode("utf-8") == py_norm


@pytest.mark.parametrize("pcm_len", [0, 2, 320, 32000, 256000])
def test_wav_header_parity(tc3_bin: Path, pcm_len: int):
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(16000)
        wf.writeframes(b"\x00" * pcm_len)
    py_hdr = buf.getvalue()[:44]

    res = subprocess.run([str(tc3_bin), "--cli", "wav-hdr", str(pcm_len)], capture_output=True)
    assert res.returncode == 0, res.stderr.decode("utf-8", errors="replace")
    assert len(res.stdout) == 44
    assert res.stdout == py_hdr


def test_boost_pcm_loudness_parity(tc3_bin: Path):
    # Case 1: near-silent (< 10 RMS) stays untouched
    silent_pcm = struct.pack("<8h", 0, 2, -2, 1, -1, 0, 3, -3)
    res_silent = subprocess.run([str(tc3_bin), "--cli", "boost-pcm"], input=silent_pcm, capture_output=True)
    assert res_silent.returncode == 0
    assert res_silent.stdout == tencent_tts.boost_pcm_loudness(silent_pcm) == silent_pcm

    # Case 2: low-level speech waveform -> boosted and soft-limited
    samples = [int(600 * ((i % 17) - 8) / 8) for i in range(400)]
    low_pcm = struct.pack(f"<{len(samples)}h", *samples)
    py_boosted = tencent_tts.boost_pcm_loudness(low_pcm)
    res_low = subprocess.run([str(tc3_bin), "--cli", "boost-pcm"], input=low_pcm, capture_output=True)
    assert res_low.returncode == 0
    assert res_low.stdout == py_boosted

    # Case 3: high-amplitude peaks -> tanh soft-limiting prevents wraparound
    loud_samples = [(-25000 if (i % 2) else 25000) for i in range(200)]
    loud_pcm = struct.pack(f"<{len(loud_samples)}h", *loud_samples)
    py_loud = tencent_tts.boost_pcm_loudness(loud_pcm)
    res_loud = subprocess.run([str(tc3_bin), "--cli", "boost-pcm"], input=loud_pcm, capture_output=True)
    assert res_loud.returncode == 0
    assert res_loud.stdout == py_loud
