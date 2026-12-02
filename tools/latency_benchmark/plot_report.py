#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
根据 analyze_sr.py 生成的 summary.json 与 frame_metrics.npz 绘制 4 张高分辨率分析图。
自动根据 summary.json 中的 target（stick / button）切换图例与坐标轴标注。

输出图片（存放在同一结果目录内）：
  - 01_e2e_latency_dist.png     : 端到端延迟分布直方图 + CDF + 边沿对比（按下/松开或上升/下降）
  - 02_e2e_and_jit_timeline.png : 全程端到端延迟、JIT 采样提前量与单帧 CPU 耗时时间序列
  - 03_usb_ack_and_margin.png   : USB ACK 间隔分布（含 NAK 标注）与装填完成安全裕量分布
  - 04_waveform_zoom.png        : 典型阶跃响应 4 通道逻辑分析仪局部放大波形
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np


def setup_style() -> None:
    plt.rcParams["font.sans-serif"] = ["Microsoft YaHei", "SimHei", "DejaVu Sans"]
    plt.rcParams["axes.unicode_minus"] = False
    plt.rcParams["figure.facecolor"] = "#FFFFFF"
    plt.rcParams["axes.facecolor"] = "#FAFBFD"
    plt.rcParams["axes.grid"] = True
    plt.rcParams["grid.alpha"] = 0.35
    plt.rcParams["grid.linestyle"] = "--"


def plot_all(result_dir: Path) -> None:
    setup_style()
    summary = json.loads((result_dir / "summary.json").read_text(encoding="utf-8"))
    data = np.load(result_dir / "frame_metrics.npz")

    target = summary.get("target", "stick")
    is_btn = (target == "button")
    target_tag = "按键 R3" if is_btn else "摇杆 RX"
    title_prefix = f"{summary['capture_name']} [{target_tag}] ({summary['inferred_mode']})"

    e2e_us = data["e2e_us"]
    e2e_t_s = data["e2e_t_s"]
    e2e_rise = data["e2e_rise_us"]
    e2e_fall = data["e2e_fall_us"]
    p_times_s = data["p_times_s"]
    jit_lead_us = data["jit_lead_us"]
    pack_margin_us = data["pack_margin_us"]
    cpu_pack_us = data["cpu_pack_us"]
    ack_dt_us = data["ack_dt_us"]
    period = float(summary["nominal_period_us"])

    # ------------------------------------------------------------------
    # 图 1：端到端延迟分布直方图 + CDF
    # ------------------------------------------------------------------
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(13, 4.8), dpi=160)
    if e2e_us.size > 0:
        bins = min(45, max(15, int(np.sqrt(e2e_us.size) * 1.5)))
        if is_btn:
            ax1.hist(e2e_fall, bins=bins, alpha=0.55, color="#2563EB", label=f"按下 Press / PD5↓ (n={e2e_fall.size})")
            ax1.hist(e2e_rise, bins=bins, alpha=0.55, color="#F97316", label=f"松开 Release / PD5↑ (n={e2e_rise.size})")
        else:
            ax1.hist(e2e_rise, bins=bins, alpha=0.55, color="#2563EB", label=f"上升沿 (n={e2e_rise.size})")
            ax1.hist(e2e_fall, bins=bins, alpha=0.55, color="#F97316", label=f"下降沿 (n={e2e_fall.size})")
        s = summary["e2e_latency_us"]["all"]
        ax1.axvline(s["mean"], color="#111827", lw=1.8, ls="-", label=f"Mean = {s['mean']:.1f} μs")
        ax1.axvline(s["p95"], color="#DC2626", lw=1.5, ls="--", label=f"P95 = {s['p95']:.1f} μs")
        ax1.set_title(f"{target_tag}端到端延迟分布 (PD5 → PD7)")
        ax1.set_xlabel("延迟 (μs)")
        ax1.set_ylabel("跳变次数")
        ax1.legend(fontsize=8.5)

        xs = np.sort(e2e_us)
        ys = np.arange(1, xs.size + 1) / xs.size * 100.0
        ax2.plot(xs, ys, color="#2563EB", lw=2.0)
        for pct, col in [(50, "#10B981"), (95, "#F59E0B"), (99, "#DC2626")]:
            v = float(np.percentile(e2e_us, pct))
            ax2.axhline(pct, color=col, lw=0.9, ls=":")
            ax2.axvline(v, color=col, lw=1.1, ls="--", label=f"P{pct} = {v:.1f} μs")
        ax2.set_title(f"{target_tag}端到端延迟累积分布 (CDF)")
        ax2.set_xlabel("延迟 (μs)")
        ax2.set_ylabel("累计百分比 (%)")
        ax2.set_ylim(0, 102)
        ax2.legend(fontsize=8.5, loc="lower right")
    else:
        ax1.text(0.5, 0.5, "无有效 PD5→PD7 端到端跳变事件\n请检查 D0(PD5) / D2(PD7) 接线与固件", ha="center", va="center", fontsize=11, color="#DC2626")
        ax2.text(0.5, 0.5, "无 CDF 数据", ha="center", va="center", fontsize=11, color="#6B7280")
    fig.suptitle(title_prefix, fontsize=12, fontweight="bold")
    fig.tight_layout()
    fig.savefig(result_dir / "01_e2e_latency_dist.png")
    plt.close(fig)

    # ------------------------------------------------------------------
    # 图 2：全程时间序列（E2E 延迟 + JIT 提前量 + CPU 耗时）
    # ------------------------------------------------------------------
    fig, axes = plt.subplots(3, 1, figsize=(13, 8.2), dpi=160, sharex=True)
    if e2e_us.size > 0:
        axes[0].scatter(e2e_t_s, e2e_us, s=10, alpha=0.75, color="#2563EB")
        axes[0].axhline(summary["e2e_latency_us"]["all"]["mean"], color="#DC2626", lw=1.2, ls="--")
        axes[0].set_ylabel("端到端延迟 (μs)")
        axes[0].set_title(f"{target_tag}端到端延迟随时间变化 (每次方波跳变)")
    else:
        axes[0].text(0.5, 0.5, "无端到端跳变数据", transform=axes[0].transAxes, ha="center", va="center", color="#DC2626")

    step = max(1, p_times_s.size // 25000)
    if p_times_s.size > 0:
        axes[1].scatter(p_times_s[::step], jit_lead_us[::step], s=2, alpha=0.35, color="#059669")
        axes[1].axhline(summary["jit_lead_us"]["p50"], color="#111827", lw=1.2, ls="--",
                        label=f"P50 = {summary['jit_lead_us']['p50']:.1f} μs")
        axes[1].set_ylabel("JIT 提前量 (μs)")
        axes[1].set_title("采样触发到主机 ACK 间隔 (PD6↑ → ACK，越小越新鲜)")
        axes[1].legend(fontsize=8.5, loc="upper right")

        axes[2].scatter(p_times_s[::step], cpu_pack_us[::step], s=2, alpha=0.35, color="#7C3AED")
        axes[2].axhline(summary["cpu_pack_us"]["mean"], color="#111827", lw=1.2, ls="--",
                        label=f"Mean = {summary['cpu_pack_us']['mean']:.2f} μs, Max = {summary['cpu_pack_us']['max']:.2f} μs")
        axes[2].set_ylabel("CPU+ADC 耗时 (μs)")
        axes[2].set_xlabel("采集时间 (s)")
        axes[2].set_title("单帧采样与组包窗口宽度 (PD6↑ → PD6↓)")
        axes[2].legend(fontsize=8.5, loc="upper right")

    fig.suptitle(title_prefix, fontsize=12, fontweight="bold")
    fig.tight_layout()
    fig.savefig(result_dir / "02_e2e_and_jit_timeline.png")
    plt.close(fig)

    # ------------------------------------------------------------------
    # 图 3：USB ACK 间隔分布 + 装填安全裕量分布
    # ------------------------------------------------------------------
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(13, 4.8), dpi=160)
    if ack_dt_us.size > 0:
        clip_hi = max(period * 2.5, float(np.percentile(ack_dt_us, 99.9)))
        clipped = np.clip(ack_dt_us, 0, clip_hi)
        ax1.hist(clipped, bins=80, color="#0284C7", alpha=0.75)
        ax1.axvline(period, color="#111827", lw=1.3, ls="--", label=f"标称周期 {period:.0f} μs")
        ax1.axvline(summary["usb_ack"]["nak_threshold_us"], color="#DC2626", lw=1.3, ls=":",
                    label=f"NAK 阈值 ({summary['usb_ack']['nak_count']} 次)")
        ax1.set_yscale("log")
        ax1.set_title(f"USB EP1 IN ACK 间隔分布 (对数纵轴, {summary['usb_ack']['effective_hz']:.2f} Hz)")
        ax1.set_xlabel("相邻 ACK 间隔 (μs)")
        ax1.set_ylabel("帧数 (log)")
        ax1.legend(fontsize=8.5)

    if pack_margin_us.size > 0:
        m_hi = min(period * 1.5, float(np.percentile(pack_margin_us, 99.9)) * 1.1)
        ax2.hist(pack_margin_us[pack_margin_us <= m_hi], bins=70, color="#10B981", alpha=0.75)
        ax2.axvline(0.0, color="#DC2626", lw=1.4, ls="-", label="0 μs (NAK 红线)")
        ax2.axvline(summary["pack_margin_us"]["p50"], color="#111827", lw=1.3, ls="--",
                    label=f"P50 = {summary['pack_margin_us']['p50']:.1f} μs, Min = {summary['pack_margin_us']['min']:.1f} μs")
        ax2.set_title("装填完成到主机 ACK 的安全裕量 (PD6↓ → ACK)")
        ax2.set_xlabel("剩余裕量 (μs)")
        ax2.set_ylabel("帧数")
        ax2.legend(fontsize=8.5)

    fig.suptitle(title_prefix, fontsize=12, fontweight="bold")
    fig.tight_layout()
    fig.savefig(result_dir / "03_usb_ack_and_margin.png")
    plt.close(fig)

    # ------------------------------------------------------------------
    # 图 4：典型阶跃响应 4 通道逻辑分析仪局部放大波形
    # ------------------------------------------------------------------
    zoom_raw = data["zoom_raw"]
    if zoom_raw.size > 0:
        fs = float(data["zoom_fs"][0])
        c_rel_us = float(data["zoom_center_rel_us"][0])
        z_e2e_us = float(data["zoom_e2e_us"][0])
        ch_order = data["ch_order"]
        decim = max(1, zoom_raw.size // 6000)
        z_sub = zoom_raw[::decim]
        t_us = (np.arange(z_sub.size) * decim) / fs * 1e6 - c_rel_us

        ch7_desc = f"BTN7/PD7 ACK-R3输出 (D{ch_order[2]})" if is_btn else f"BTN7/PD7 ACK-RX输出 (D{ch_order[2]})"
        labels = [
            f"BTN5/PD5 方波激励 (D{ch_order[0]})",
            f"BTN6/PD6 采样+组包 (D{ch_order[1]})",
            ch7_desc,
            f"BTN8/PB3 EP1 IN ACK (D{ch_order[3]})",
        ]
        colors = ["#2563EB", "#7C3AED", "#DC2626", "#059669"]

        fig, axes = plt.subplots(4, 1, figsize=(13, 6.2), dpi=160, sharex=True)
        for ax, ch, lbl, col in zip(axes, ch_order, labels, colors):
            sig = ((z_sub >> int(ch)) & 1).astype(np.float32)
            ax.step(t_us, sig, where="post", color=col, lw=1.4)
            ax.fill_between(t_us, 0, sig, step="post", color=col, alpha=0.14)
            ax.set_ylim(-0.2, 1.35)
            ax.set_yticks([0, 1])
            ax.set_ylabel(lbl, fontsize=8.5, rotation=0, ha="right", va="center", labelpad=8)
            ax.axvline(0.0, color="#2563EB", lw=1.0, ls="--", alpha=0.7)
            ax.axvline(z_e2e_us, color="#DC2626", lw=1.0, ls="--", alpha=0.7)

        axes[0].annotate(
            f"Δt_E2E = {z_e2e_us:.2f} μs",
            xy=(z_e2e_us, 1.05),
            xytext=(z_e2e_us * 0.5, 1.18),
            ha="center",
            fontsize=9.5,
            fontweight="bold",
            color="#DC2626",
            arrowprops=dict(arrowstyle="<->", color="#DC2626", lw=1.2),
        )
        axes[-1].set_xlabel("相对方波跳变沿时间 (μs)")
        fig.suptitle(f"{title_prefix} — 典型阶跃局部放大波形", fontsize=12, fontweight="bold")
        fig.tight_layout()
        fig.savefig(result_dir / "04_waveform_zoom.png")
        plt.close(fig)


def main() -> int:
    ap = argparse.ArgumentParser(description="根据分析结果目录绘制 4 张延迟分析图")
    ap.add_argument("result_dir", type=Path, help="analyze_sr.py 输出的结果目录")
    args = ap.parse_args()
    rdir = args.result_dir.resolve()
    if not (rdir / "summary.json").exists():
        print(f"错误：{rdir} 中缺少 summary.json，请先运行 analyze_sr.py", file=sys.stderr)
        return 1
    plot_all(rdir)
    print(f"[OK] 已生成分析图 -> {rdir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
