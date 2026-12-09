# SPDX-License-Identifier: Apache-2.0
"""Automated CI guard ensuring every firmware on-screen string matches YamiUI OTF glyphs and main.json charsets."""

from __future__ import annotations

import json
import pathlib
import re
import struct


ROOT = pathlib.Path(__file__).resolve().parents[2]
APP_HELLO_DIR = ROOT / "firmware" / "yami" / "components" / "app_hello"
MAIN_JSON = APP_HELLO_DIR / "ui" / "main.json"
APP_HELLO_C = APP_HELLO_DIR / "app_hello.c"
RUNTIME_C = ROOT / "firmware" / "yami" / "main" / "yami_runtime.c"
LOCAL_ENGINE_C = ROOT / "firmware" / "yami" / "main" / "yami_local_engine.c"


def _read_otf_cmap(otf_path: pathlib.Path) -> set[str]:
    data = otf_path.read_bytes()
    num_tables = struct.unpack(">H", data[4:6])[0]
    tables: dict[str, tuple[int, int]] = {}
    for i in range(num_tables):
        off = 12 + i * 16
        tag = data[off : off + 4].decode("latin1")
        t_off, t_len = struct.unpack(">II", data[off + 8 : off + 16])
        tables[tag] = (t_off, t_len)
    cmap_off, _ = tables["cmap"]
    num_sub = struct.unpack(">H", data[cmap_off + 2 : cmap_off + 4])[0]
    cps: set[int] = set()
    for i in range(num_sub):
        rec = cmap_off + 4 + i * 8
        _pid, _eid, sub_off = struct.unpack(">HHI", data[rec : rec + 8])
        st = cmap_off + sub_off
        fmt = struct.unpack(">H", data[st : st + 2])[0]
        if fmt == 4:
            seg_cnt = struct.unpack(">H", data[st + 6 : st + 8])[0] // 2
            end_codes = struct.unpack(f">{seg_cnt}H", data[st + 14 : st + 14 + 2 * seg_cnt])
            start_codes = struct.unpack(
                f">{seg_cnt}H", data[st + 16 + 2 * seg_cnt : st + 16 + 4 * seg_cnt]
            )
            for s, e in zip(start_codes, end_codes):
                if s != 0xFFFF:
                    cps.update(range(s, e + 1))
        elif fmt == 12:
            n_groups = struct.unpack(">I", data[st + 12 : st + 16])[0]
            for g in range(n_groups):
                goff = st + 16 + g * 12
                sc, ec, _ = struct.unpack(">III", data[goff : goff + 12])
                cps.update(range(sc, ec + 1))
    return {chr(c) for c in cps}


def _extract_c_string_array(source: str, ident: str) -> str:
    m = re.search(rf"static const char {re.escape(ident)}\[\]\s*=\s*(.*?);", source, re.S)
    assert m is not None, f"Missing {ident} in app_hello.c"
    parts = re.findall(r'"([^"]*)"', m.group(1))
    assert parts, f"Empty {ident} in app_hello.c"
    return "".join(parts)


def test_main_json_charsets_subset_of_otf_and_consistent():
    mj = json.loads(MAIN_JSON.read_text(encoding="utf-8"))
    reg_cps = _read_otf_cmap(APP_HELLO_DIR / "ui" / "fonts" / "YamiUI-Regular.otf")
    bold_cps = _read_otf_cmap(APP_HELLO_DIR / "ui" / "fonts" / "YamiUI-Bold.otf")

    labels: dict[str, tuple[set[str], set[str]]] = {}
    for obj in mj["objects"]:
        if obj.get("type") != "label":
            continue
        name = obj["name"]
        font = obj.get("font", mj.get("font", ""))
        otf = bold_cps if "Bold" in font else reg_cps
        cs = set(obj.get("font_charset", ""))
        missing_in_otf = sorted(cs - otf)
        assert not missing_in_otf, f"{name} font_charset has chars missing from {font}: {missing_in_otf}"
        default_text = obj.get("text", "")
        missing_default = [c for c in default_text if c not in cs]
        assert not missing_default, f"{name} default text missing from font_charset: {missing_default}"
        labels[name] = (cs, otf)

    mode_cs, _ = labels["mode_tag"]
    title_cs, _ = labels["main_title"]
    assert mode_cs.issubset(title_cs), f"mode_tag chars not in main_title: {sorted(mode_cs - title_cs)}"
    for ch in "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-. ":
        assert ch in mode_cs, f"ASCII char {ch!r} missing from mode_tag.font_charset"

    ah = APP_HELLO_C.read_text(encoding="utf-8")
    assert _extract_c_string_array(ah, "k_mode_tag_charset") == next(
        o["font_charset"] for o in mj["objects"] if o.get("name") == "mode_tag"
    )
    assert _extract_c_string_array(ah, "k_main_title_charset") == next(
        o["font_charset"] for o in mj["objects"] if o.get("name") == "main_title"
    )


def test_all_ui_strings_renderable():
    mj = json.loads(MAIN_JSON.read_text(encoding="utf-8"))
    labels = {
        obj["name"]: set(obj["font_charset"])
        for obj in mj["objects"]
        if obj.get("type") == "label"
    }
    ah = APP_HELLO_C.read_text(encoding="utf-8")

    for name, fn in [
        ("status_label", "gsp_hello_status_label_set_text"),
        ("mode_tag", "gsp_hello_mode_tag_set_text"),
        ("main_title", "gsp_hello_main_title_set_text"),
        ("sub_line", "gsp_hello_sub_line_set_text"),
    ]:
        for m in re.finditer(rf'{fn}\([^,]+,\s*"([^"]*)"\)', ah):
            miss = [c for c in m.group(1) if c not in labels[name]]
            assert not miss, f"app_hello.c {fn}({m.group(1)!r}) missing in {name}: {miss}"

    for m in re.finditer(r"set_bottom_hints\([^,]+,\s*([^,]+),\s*([^)]+)\)", ah):
        for idx, slot in ((1, "left_hint"), (2, "right_hint")):
            for sm in re.finditer(r'"([^"]*)"', m.group(idx)):
                miss = [c for c in sm.group(1) if c not in labels[slot]]
                assert not miss, f"app_hello.c {slot}({sm.group(1)!r}) missing: {miss}"

    # Verify standalone runtime home banner & reminder banner strings fit sub_line
    rt = RUNTIME_C.read_text(encoding="utf-8")
    for line in rt.splitlines():
        if "ESP_LOG" in line:
            continue
        for m in re.finditer(r'"([^"]*[\u4e00-\u9fff][^"]*)"', line):
            clean = re.sub(r"%[-+0-9.]*[dfsux]", "", m.group(1))
            miss = [c for c in clean if c not in labels["sub_line"]]
            assert not miss, f"yami_runtime.c ({m.group(1)!r}) missing in sub_line: {miss}"

    # Verify default student names and fallback task/dictation labels
    le = LOCAL_ENGINE_C.read_text(encoding="utf-8")
    for tok in ("小禾", "乐乐"):
        assert all(c in labels["mode_tag"] and c in labels["main_title"] for c in tok)
    for tok in ("语文", "数学", "英语", "科学", "今日", "今日作业", "语音听写", "课文朗读", "练习册", " · "):
        assert all(c in labels["main_title"] for c in tok), f"Missing glyph for task label token {tok!r}"
    assert "safe_ui_subject" in le
