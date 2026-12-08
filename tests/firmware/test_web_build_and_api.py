# SPDX-License-Identifier: Apache-2.0
"""Verify embedded Web UI build packager, size budget, gzip validity, and offline constraints."""

import gzip
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
WEB_HTML = ROOT / "firmware" / "yami" / "web" / "index.html"
PACKAGER = ROOT / "tools" / "build_firmware_web.py"
OUT_GZ = ROOT / "firmware" / "yami" / "main" / "web_ui.html.gz"
MAX_GZ_BYTES = 46080  # 45 KB


def test_build_firmware_web_generates_valid_compact_gzip():
    assert PACKAGER.exists(), f"Missing packager script: {PACKAGER}"
    assert WEB_HTML.exists(), f"Missing source HTML: {WEB_HTML}"

    proc = subprocess.run(
        [sys.executable, str(PACKAGER)],
        cwd=str(ROOT),
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, f"Packager failed:\nstdout={proc.stdout}\nstderr={proc.stderr}"
    assert OUT_GZ.exists(), f"Missing generated gzip output: {OUT_GZ}"

    gz_bytes = OUT_GZ.read_bytes()
    assert len(gz_bytes) > 0
    assert len(gz_bytes) <= MAX_GZ_BYTES, f"web_ui.html.gz too large: {len(gz_bytes)} > {MAX_GZ_BYTES}"
    assert gz_bytes[:2] == b"\x1f\x8b", "Invalid gzip magic header"

    html = gzip.decompress(gz_bytes).decode("utf-8")
    assert "<html" in html.lower()
    assert "/api/status" in html
    assert "/api/config" in html
    assert "/api/backup" in html
    assert "/api/test" in html
    assert "X-Yami-Pin" in html

    # Zero external CDN links or scripts
    ext_script = re.search(r'<script[^>]+src\s*=\s*["\']https?://', html, re.IGNORECASE)
    ext_link = re.search(r'<link[^>]+href\s*=\s*["\']https?://', html, re.IGNORECASE)
    assert ext_script is None, f"External script CDN URL forbidden: {ext_script.group(0)}"
    assert ext_link is None, f"External stylesheet CDN URL forbidden: {ext_link.group(0)}"


def test_source_html_contains_required_ui_sections():
    assert WEB_HTML.exists(), f"Missing source HTML: {WEB_HTML}"
    raw = WEB_HTML.read_text(encoding="utf-8")

    ext_script = re.search(r'<script[^>]+src\s*=\s*["\']https?://', raw, re.IGNORECASE)
    ext_link = re.search(r'<link[^>]+href\s*=\s*["\']https?://', raw, re.IGNORECASE)
    assert ext_script is None
    assert ext_link is None

    for endpoint in (
        "/api/status",
        "/api/config",
        "/api/students",
        "/api/assignments",
        "/api/dictations",
        "/api/routines",
        "/api/pet",
        "/api/backup",
        "/api/test",
    ):
        assert endpoint in raw, f"Missing endpoint reference in index.html: {endpoint}"

    # Verify breed catalog & message contract parity with yami_local_engine.c / yami_web.c
    assert "星云小龙" in raw
    assert "樱花灵狐" in raw
    assert "柯基犬" not in raw
    assert "垂耳兔" not in raw
    assert "r.message" in raw
    assert "p.breed_cn || p.breed" in raw
    assert "p.foods" in raw
