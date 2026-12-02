#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
横向对比多个已分析的结果目录（支持摇杆/按键、极速模式 vs 兼容模式、急切消抖 vs 对称消抖）。
输出对比 Markdown 表格与叠加 CDF/箱线对比图。
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import List

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np


def main() -> int:
    ap = argparse.ArgumentParser(description="对比多个延迟分析结果目录")
    ap.add_argument("dirs", nargs="+", type=Path, help="2 个及以上结果目录")
    ap.add_argument("-o", "--out", type=Path, default=Path("comparison.png"), help="对比图输出路径")
    args = ap.parse_args()

    plt.rcParams["font.sans-serif"] = ["Microsoft YaHei", "SimHei", "DejaVu Sans"]
    plt.rcParams["axes.unicode_minus"] = False

    summaries = []
    arrays: List[np.ndarray] = []
    names: List[str] = []

    for d in args.dirs:
        rd = d.resolve()
        if not (rd / "summary.json").exists():
            print(f"错误：{rd} 缺少 summary.json", file=sys.stderr)
            return 1
        s = json.loads((rd / "summary.json").read_text(encoding="utf-8"))
        arr = np.load(rd / "frame_metrics.npz")["e2e_us"]
        summaries.append(s)
        arrays.append(arr)
        tag = "按键" if s.get("target") == "button" else "摇杆"
        names.append(f"{s['capture_name']} ({tag})")

    print("\n| 采集名称 | 目标 | 模式 | 有效Hz | NAK | E2E Min | E2E Mean | E2E P50 | E2E P95 | E2E P99 | JIT提前量P50 | CPU耗时Mean |")
    print("| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
    for s in summaries:
        e = s["e2e_latency_us"]["all"]
        j = s["jit_lead_us"]
        c = s["cpu_pack_us"]
        a = s["usb_ack"]
        tag = "按键" if s.get("target") == "button" else "摇杆"
        if e["count"] > 0:
            print(
                f"| {s['capture_name']} | {tag} | {s['inferred_mode']} | {a['effective_hz']:.1f} | {a['nak_count']} | "
                f"{e['min']:.1f} | **{e['mean']:.1f}** | {e['p50']:.1f} | {e['p95']:.1f} | {e['p99']:.1f} | "
                f"{j['p50']:.1f} | {c['mean']:.2f} |"
            )
        else:
            print(
                f"| {s['capture_name']} | {tag} | {s['inferred_mode']} | {a['effective_hz']:.1f} | {a['nak_count']} | "
                f"- | - | - | - | - | {j['p50']:.1f} | {c['mean']:.2f} |"
            )

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(13, 4.8), dpi=160)
    colors = ["#2563EB", "#F97316", "#059669", "#7C3AED", "#DC2626"]
    valid_arrays, valid_names = [], []
    for i, (name, arr) in enumerate(zip(names, arrays)):
        if arr.size == 0:
            continue
        xs = np.sort(arr)
        ys = np.arange(1, xs.size + 1) / xs.size * 100.0
        ax1.plot(xs, ys, lw=2.0, color=colors[i % len(colors)], label=f"{name} (mean={np.mean(arr):.1f} μs)")
        valid_arrays.append(arr)
        valid_names.append(name)

    ax1.set_title("端到端延迟 CDF 对比")
    ax1.set_xlabel("端到端延迟 (μs)")
    ax1.set_ylabel("累计百分比 (%)")
    ax1.grid(True, alpha=0.35, ls="--")
    if valid_arrays:
        ax1.legend(fontsize=8.5)
        ax2.boxplot(valid_arrays, tick_labels=valid_names, showmeans=True)
    ax2.set_title("端到端延迟箱线对比")
    ax2.set_ylabel("端到端延迟 (μs)")
    ax2.grid(True, alpha=0.35, ls="--")

    fig.tight_layout()
    out_path = args.out.resolve()
    fig.savefig(out_path)
    plt.close(fig)
    print(f"\n[OK] 对比图已保存 -> {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
