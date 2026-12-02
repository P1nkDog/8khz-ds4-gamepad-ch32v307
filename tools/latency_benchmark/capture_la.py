#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
一键调用 CH32H417WEU6 逻辑分析仪无头引擎 (u3la-engine.exe) 采集 4 通道延迟探针波形 (.sr)。

默认保存至仓库 tools/local/captures/（已被 .gitignore 忽略），并自动打印 4 通道活动状态体检，
方便立即发现接错通道、未短接激励线或阈值电压异常等问题。
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from datetime import datetime
from pathlib import Path

DEFAULT_ENGINE_CANDIDATES = [
    os.environ.get("U3LA_ENGINE_BIN", ""),
    r"D:\handoff\LA-AI-BATCH-03-PHASE-2A\bin\u3la-engine.exe",
    r"D:\project\逻辑分析仪\U3LogicAnalyzer-WEU6\u3la-ai\engine\build\u3la-engine.exe",
]


def find_engine_bin(explicit: str | None = None) -> Path | None:
    if explicit:
        p = Path(explicit)
        if p.is_file():
            return p
    for cand in DEFAULT_ENGINE_CANDIDATES:
        if cand and Path(cand).is_file():
            return Path(cand)
    which = shutil.which("u3la-engine.exe") or shutil.which("u3la-engine")
    return Path(which) if which else None


def main() -> int:
    ap = argparse.ArgumentParser(description="调用 CH32H417 逻辑分析仪采集 4 通道 .sr 延迟波形")
    ap.add_argument("-o", "--output", type=Path, default=None, help="输出 .sr 路径（默认 tools/local/captures/<name>.sr）")
    ap.add_argument("--name", type=str, default=None, help="采集名称前缀（默认 button_100mhz_10s_<时间戳>）")
    ap.add_argument("--samplerate", type=str, default="100M", help="采样率（默认 100M）")
    ap.add_argument("--duration-ms", type=float, default=10000.0, help="采集时长 ms（默认 10000 = 10s）")
    ap.add_argument("--threshold-v", type=float, default=1.65, help="逻辑阈值电压 V（3.3V CMOS 推荐 1.65V）")
    ap.add_argument("--keep-channels", type=str, default="D0,D1,D2,D3", help="保留通道列表（默认 D0,D1,D2,D3）")
    ap.add_argument("--timeout-ms", type=int, default=120000, help="采集超时 ms（默认 120000）")
    ap.add_argument("--engine", type=str, default=None, help="手动指定 u3la-engine.exe 路径")
    args = ap.parse_args()

    engine = find_engine_bin(args.engine)
    if not engine:
        print("[ERR] 未找到 u3la-engine.exe，请通过 --engine 或环境变量 U3LA_ENGINE_BIN 指定。", file=sys.stderr)
        return 1

    if args.output:
        out_path = args.output.resolve()
    else:
        repo_root = Path(__file__).resolve().parents[2]
        cap_dir = repo_root / "tools" / "local" / "captures"
        cap_dir.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        stem = args.name if args.name else f"lat_{args.samplerate}_{int(args.duration_ms)}ms_{stamp}"
        out_path = cap_dir / f"{stem}.sr"

    out_path.parent.mkdir(parents=True, exist_ok=True)

    cmd = [
        str(engine),
        "capture",
        "--driver", "wch-ch32h417",
        "--mode", "logic",
        "--channels", "8",
        "--keep-channels", args.keep_channels,
        "--samplerate", args.samplerate,
        "--duration-ms", str(args.duration_ms),
        "--threshold-v", str(args.threshold_v),
        "--timeout-ms", str(args.timeout_ms),
        "--output", str(out_path),
    ]
    print(f"[INFO] 启动采集: {' '.join(cmd)}")
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")

    if proc.returncode != 0:
        print(f"[ERR] 采集失败 (exit={proc.returncode}):\n{proc.stderr[-1500:]}\n{proc.stdout[-1500:]}", file=sys.stderr)
        return proc.returncode

    try:
        payload = json.loads(proc.stdout.strip())
    except json.JSONDecodeError:
        print(f"[ERR] 引擎输出非合法 JSON:\n{proc.stdout[-1500:]}", file=sys.stderr)
        return 1

    print(f"[OK] 采集完成 -> {payload.get('output')}")
    print(f"     采样率: {payload.get('samplerate_hz', 0)/1e6:.1f} MHz | 点数: {payload.get('captured_samples', 0):,} | 阈值: {payload.get('threshold_v', 0):.3f} V")
    trust = payload.get("trust", {})
    if trust.get("hardware_overflow"):
        print(f"[WARN] 硬件 FIFO 溢出警告: {trust.get('warning')}")

    print("     通道体检:")
    keep_set = {c.strip().upper() for c in args.keep_channels.split(",")}
    for ch in payload.get("channel_stats", []):
        if ch["channel"].upper() in keep_set:
            print(
                f"       - {ch['channel']}: edges={ch['edges']:>7,} | duty={ch['duty_cycle_pct']:6.2f}% | "
                f"est_freq={ch['est_freq_hz']:8.2f} Hz | {ch['activity']}"
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
