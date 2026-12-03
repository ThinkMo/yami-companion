#!/usr/bin/env python3
"""Cross-platform ultra-minimal launcher for Yami Learning Companion (Windows / Linux / macOS).

Designed for effortless sharing and one-command local setup via any AI coding agent
(Antigravity, Codex, WorkBuddy, Claude Code, Cursor, etc.):
  - Zero Docker required (uses local SQLite + in-memory Graphiti out of the box)
  - Zero Bash required (pure Python stdlib, works in Windows PowerShell/CMD, Linux, macOS)

Usage:
    python yami.py demo    # Auto-setup + seed demo data + start Guardian Web on :8000
    python yami.py setup   # Create .venv, install lightweight dependencies, copy .env.example
    python yami.py start   # Start API + Worker (+ DingTalk Stream / dws poller if configured)
    python yami.py test    # Run pytest suite
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.request

ROOT = Path(__file__).resolve().parent
VENV_DIR = ROOT / ".venv"
IS_WIN = platform.system() == "Windows"


def venv_bin(name: str) -> Path:
    if IS_WIN:
        return VENV_DIR / "Scripts" / f"{name}.exe"
    return VENV_DIR / "bin" / name


def get_lan_ip() -> str:
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except Exception:
        return "127.0.0.1"


def cmd_setup(prod: bool = False) -> None:
    print(f"==> [Yami Setup] OS={platform.system()} Python={sys.version.split()[0]}")
    if not VENV_DIR.exists():
        print("==> Creating virtual environment (.venv)...")
        subprocess.check_call([sys.executable, "-m", "venv", str(VENV_DIR)])

    py = str(venv_bin("python"))
    extra = ".[dev,prod]" if prod else ".[dev]"
    print(f"==> Installing packages ({extra})...")
    subprocess.check_call([py, "-m", "pip", "install", "--upgrade", "pip"])
    subprocess.check_call([py, "-m", "pip", "install", "-e", extra], cwd=str(ROOT))

    env_file = ROOT / ".env"
    example_file = ROOT / ".env.example"
    if not env_file.exists() and example_file.exists():
        shutil.copyfile(example_file, env_file)
        print("==> Created .env from .env.example (edit it to add Doubao Seed / DeepSeek keys).")

    print("\n✅ Setup complete! Run: python yami.py start  (or: python yami.py demo)")


def _wait_api_ready(url: str, timeout_s: float = 15.0) -> bool:
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        try:
            with urllib.request.urlopen(url, timeout=1.5) as r:
                if r.status == 200:
                    return True
        except Exception:
            time.sleep(0.4)
    return False


def cmd_start(port: int = 8000, seed_demo: bool = False, with_dingtalk: bool = True) -> None:
    py = venv_bin("python")
    if not py.exists():
        print("==> .venv not found, running first-time setup automatically...")
        cmd_setup(prod=False)

    py_str = str(py)
    env = os.environ.copy()
    env["YAMI_DEMO_MODE"] = "true" if seed_demo else "false"
    if seed_demo:
        demo_dir = ROOT / ".yami_run"
        demo_dir.mkdir(exist_ok=True)
        env["YAMI_DATABASE_URL"] = f"sqlite:///{(demo_dir / 'demo.db').as_posix()}"
    local_bin = str(Path.home() / ".local" / "bin")
    env["PATH"] = f"{local_bin}{os.pathsep}{env.get('PATH', '')}"

    procs: list[tuple[str, subprocess.Popen]] = []

    def spawn(label: str, args: list[str]) -> None:
        print(f"==> Starting {label}...")
        p = subprocess.Popen(args, cwd=str(ROOT), env=env)
        procs.append((label, p))

    # 1. Core API + Guardian Web
    spawn(
        "yami-api",
        [py_str, "-m", "uvicorn", "backend.api.main:app", "--host", "0.0.0.0", "--port", str(port)],
    )
    # 2. Background Worker (Reminders + Graphiti Outbox)
    spawn("yami-worker", [py_str, "-m", "backend.worker"])

    # 3. Optional DingTalk Stream & dws Poller (only if configured / installed)
    if with_dingtalk:
        if shutil.which("dws", path=env["PATH"]):
            spawn("yami-dws-poller", [py_str, "-m", "backend.adapters.dws_poller", "--interval", "120"])

    if _wait_api_ready(f"http://127.0.0.1:{port}/health"):
        if seed_demo:
            try:
                req = urllib.request.Request(
                    f"http://127.0.0.1:{port}/v1/guardian/dev/seed-demo",
                    data=b"{}",
                    headers={"Content-Type": "application/json"},
                    method="POST",
                )
                with urllib.request.urlopen(req, timeout=10):
                    print("==> Seeded demo family & assignments.")
            except Exception as exc:
                print(f"==> Demo seed skipped: {exc}")

        if with_dingtalk:
            spawn("yami-dingtalk-stream", [py_str, "-m", "backend.adapters.dingtalk_stream"])

        lan_ip = get_lan_ip()
        print("\n" + "=" * 64)
        print(f"  Yami Learning Companion is running! ({platform.system()})")
        print(f"  Guardian Web (Local):  http://127.0.0.1:{port}/guardian")
        print(f"  Guardian Web (LAN):    http://{lan_ip}:{port}/guardian")
        print(f"  Mosaico Backend URL:   http://{lan_ip}:{port}")
        print("  Press Ctrl+C to stop all services cleanly.")
        print("=" * 64 + "\n")

    def shutdown(*_args) -> None:
        print("\n==> Stopping all Yami services...")
        for label, p in reversed(procs):
            if p.poll() is None:
                p.terminate()
        for _, p in procs:
            try:
                p.wait(timeout=4)
            except subprocess.TimeoutExpired:
                p.kill()
        sys.exit(0)

    signal.signal(signal.SIGINT, shutdown)
    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, shutdown)

    try:
        while True:
            time.sleep(1.0)
            # If the core API exits unexpectedly, stop everything
            if procs and procs[0][1].poll() is not None:
                print(f"==> {procs[0][0]} exited with code {procs[0][1].returncode}")
                shutdown()
    except KeyboardInterrupt:
        shutdown()


def cmd_workbuddy(port: int = 8000) -> None:
    """Configure .workbuddy/mcp.json with the local venv Python and start Yami in workbuddy profile."""
    py = venv_bin("python")
    if not py.exists():
        cmd_setup(prod=False)
    wb_dir = ROOT / ".workbuddy"
    wb_dir.mkdir(exist_ok=True)
    mcp_cfg = {
        "mcpServers": {
            "yami-companion": {
                "command": str(py.absolute()),
                "args": ["-m", "backend.mcp_server"],
                "cwd": str(ROOT.resolve()),
                "env": {
                    "YAMI_BACKEND_PROFILE": "workbuddy",
                },
            }
        }
    }
    mcp_path = wb_dir / "mcp.json"
    mcp_path.write_text(json.dumps(mcp_cfg, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.environ["YAMI_BACKEND_PROFILE"] = "workbuddy"
    print(f"==> Generated WorkBuddy MCP config: {mcp_path}")
    print("==> In WorkBuddy, trust 'yami-companion' MCP and drop homework photos/notices directly (zero extra API keys!).")
    cmd_start(port=port, seed_demo=False, with_dingtalk=False)


def cmd_export(family_id: str, output_path: str, include_conversations: bool = False) -> None:
    py = venv_bin("python")
    if not py.exists():
        cmd_setup(prod=False)
    script = (
        "import json, sys; from backend.db import SessionLocal, init_db; "
        "from backend.services.migration import export_family_bundle; "
        "init_db(); "
        "db = SessionLocal(); "
        "data = export_family_bundle(db, sys.argv[1], include_conversations=(sys.argv[3] == '1')); "
        "open(sys.argv[2], 'w', encoding='utf-8').write(json.dumps(data, ensure_ascii=False, indent=2)); "
        "print(f'Exported family {sys.argv[1]} -> {sys.argv[2]} (bundle_id={data[\"bundle_id\"]})')"
    )
    raise SystemExit(
        subprocess.call(
            [str(py), "-c", script, family_id, output_path, "1" if include_conversations else "0"],
            cwd=str(ROOT),
        )
    )


def cmd_import(family_id: str, input_path: str) -> None:
    py = venv_bin("python")
    if not py.exists():
        cmd_setup(prod=False)
    script = (
        "import json, sys; from backend.db import SessionLocal, init_db; "
        "from backend.services.migration import import_family_bundle; "
        "init_db(); "
        "db = SessionLocal(); "
        "bundle = json.loads(open(sys.argv[2], 'r', encoding='utf-8').read()); "
        "res = import_family_bundle(db, sys.argv[1], bundle); "
        "print(json.dumps(res, ensure_ascii=False, indent=2))"
    )
    raise SystemExit(subprocess.call([str(py), "-c", script, family_id, input_path], cwd=str(ROOT)))


def cmd_test() -> None:
    py = venv_bin("python")
    if not py.exists():
        cmd_setup(prod=False)
    raise SystemExit(subprocess.call([str(py), "-m", "pytest", "-q"], cwd=str(ROOT)))


def main() -> None:
    parser = argparse.ArgumentParser(description="Yami Learning Companion cross-platform launcher")
    sub = parser.add_subparsers(dest="command", required=True)

    p_setup = sub.add_parser("setup", help="Create .venv and install dependencies")
    p_setup.add_argument("--prod", action="store_true", help="Also install PostgreSQL & Neo4j drivers")

    p_start = sub.add_parser("start", help="Start Yami services (API + Worker + optional DingTalk)")
    p_start.add_argument("--port", type=int, default=8000)
    p_start.add_argument("--no-dingtalk", action="store_true")

    p_demo = sub.add_parser("demo", help="Auto-setup, seed demo data, and start immediately")
    p_demo.add_argument("--port", type=int, default=8000)

    p_wb = sub.add_parser("workbuddy", help="Generate .workbuddy/mcp.json and start in WorkBuddy local mode")
    p_wb.add_argument("--port", type=int, default=8000)

    p_exp = sub.add_parser("export", help="Export a portable family migration bundle JSON")
    p_exp.add_argument("--family", default="fam_a")
    p_exp.add_argument("-o", "--output", default="yami-family-bundle.json")
    p_exp.add_argument("--include-conversations", action="store_true")

    p_imp = sub.add_parser("import", help="Import a family migration bundle JSON into target family")
    p_imp.add_argument("input", help="Path to exported bundle JSON")
    p_imp.add_argument("--family", default="fam_a")

    sub.add_parser("test", help="Run pytest suite")

    args = parser.parse_args()
    if args.command == "setup":
        cmd_setup(prod=args.prod)
    elif args.command == "start":
        cmd_start(port=args.port, seed_demo=False, with_dingtalk=not args.no_dingtalk)
    elif args.command == "demo":
        cmd_start(port=args.port, seed_demo=True, with_dingtalk=False)
    elif args.command == "workbuddy":
        cmd_workbuddy(port=args.port)
    elif args.command == "export":
        cmd_export(args.family, args.output, include_conversations=args.include_conversations)
    elif args.command == "import":
        cmd_import(args.family, args.input)
    elif args.command == "test":
        cmd_test()


if __name__ == "__main__":
    main()
