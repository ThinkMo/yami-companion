#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Package firmware/yami/web/index.html into gzipped firmware/yami/main/web_ui.html.gz (<= 45 KB)."""

from __future__ import annotations

import gzip
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SRC_HTML = ROOT / "firmware" / "yami" / "web" / "index.html"
OUT_GZ = ROOT / "firmware" / "yami" / "main" / "web_ui.html.gz"
MAX_GZ_BYTES = 46080  # 45 KB


def validate_offline_html(html: str) -> None:
    ext_script = re.search(r'<script[^>]+src\s*=\s*["\']https?://', html, re.IGNORECASE)
    if ext_script:
        raise ValueError(f"External script CDN URL forbidden in embedded UI: {ext_script.group(0)}")
    ext_link = re.search(r'<link[^>]+href\s*=\s*["\']https?://', html, re.IGNORECASE)
    if ext_link:
        raise ValueError(f"External link CDN URL forbidden in embedded UI: {ext_link.group(0)}")


def minify_html_safe(html: str) -> str:
    # Strip HTML comments while preserving conditional or literal script/style contents safely
    # First split around <script>...</script> so JS string literals aren't altered
    parts = re.split(r"(<script\b[^>]*>.*?</script>)", html, flags=re.IGNORECASE | re.DOTALL)
    out: list[str] = []
    for idx, part in enumerate(parts):
        if idx % 2 == 1:
            # Inside <script>...</script>: only trim leading/trailing whitespace per line and drop blank lines
            lines = [ln.strip() for ln in part.splitlines() if ln.strip()]
            out.append("\n".join(lines))
        else:
            cleaned = re.sub(r"<!--.*?-->", "", part, flags=re.DOTALL)
            lines = [ln.strip() for ln in cleaned.splitlines() if ln.strip()]
            out.append("\n".join(lines))
    return "\n".join(out) + "\n"


def build() -> int:
    if not SRC_HTML.exists():
        print(f"ERROR: Source HTML not found: {SRC_HTML}", file=sys.stderr)
        return 1

    raw = SRC_HTML.read_text(encoding="utf-8")
    validate_offline_html(raw)
    compact = minify_html_safe(raw)
    validate_offline_html(compact)

    gz_data = gzip.compress(compact.encode("utf-8"), compresslevel=9, mtime=0)
    if len(gz_data) > MAX_GZ_BYTES:
        print(
            f"ERROR: Gzipped Web UI exceeds {MAX_GZ_BYTES} bytes ({len(gz_data)} bytes)",
            file=sys.stderr,
        )
        return 1

    OUT_GZ.parent.mkdir(parents=True, exist_ok=True)
    OUT_GZ.write_bytes(gz_data)
    print(
        f"Built {OUT_GZ.relative_to(ROOT)}: raw={len(raw.encode('utf-8'))}B, "
        f"minified={len(compact.encode('utf-8'))}B, gzip={len(gz_data)}B "
        f"(limit={MAX_GZ_BYTES}B)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(build())
