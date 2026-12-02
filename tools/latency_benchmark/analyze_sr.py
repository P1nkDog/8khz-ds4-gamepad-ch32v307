#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
流式解析 sigrok (.sr) 逻辑分析仪采集文件，计算 CH32V307 8kHz DS4 手柄
摇杆（--target stick）或按键（--target button）端到端延迟与 USB JIT 指标。

默认输出目录：与输入 .sr 文件同级的同名文件夹（例如 foo.sr -> foo/）。
输出文件：
  - summary.json       : 全量统计指标（供程序/Agent/画图脚本读取）
  - frame_metrics.npz  : 精简数组与示例波形切片（供 plot_report.py 直接出图）
  - e2e_events.csv     : 每一次方波跳变的端到端延迟明细
  - report.md          : 人类与 AI Agent 可直接阅读的中文分析摘要
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import sys
import zipfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np


def parse_samplerate(text: str) -> float:
    m = re.search(r"samplerate\s*=\s*([0-9.]+)\s*([kMG]?Hz)", text, re.IGNORECASE)
    if not m:
        raise ValueError("metadata 中未找到 samplerate")
    val = float(m.group(1))
    unit = m.group(2).lower()
    scale = {"hz": 1.0, "khz": 1e3, "mhz": 1e6, "ghz": 1e9}[unit]
    return val * scale


def parse_metadata(meta_text: str) -> Dict[str, object]:
    sr = parse_samplerate(meta_text)
    m_unit = re.search(r"unitsize\s*=\s*(\d+)", meta_text)
    unitsize = int(m_unit.group(1)) if m_unit else 1
    m_cap = re.search(r"capturefile\s*=\s*(\S+)", meta_text)
    capturefile = m_cap.group(1) if m_cap else "logic-1"
    probes = {}
    for line in meta_text.splitlines():
        mp = re.match(r"probe(\d+)\s*=\s*(.+)", line.strip())
        if mp:
            probes[int(mp.group(1)) - 1] = mp.group(2).strip()
    return {
        "samplerate_hz": sr,
        "unitsize": unitsize,
        "capturefile": capturefile,
        "probes": probes,
    }


def list_logic_chunks(zf: zipfile.ZipFile, prefix: str) -> List[str]:
    pat = re.compile(rf"^{re.escape(prefix)}-(\d+)$")
    chunks = []
    for name in zf.namelist():
        m = pat.match(name)
        if m:
            chunks.append((int(m.group(1)), name))
    chunks.sort(key=lambda x: x[0])
    if not chunks:
        if prefix in zf.namelist():
            return [prefix]
        raise ValueError(f"压缩包中未找到 {prefix}-* 数据块")
    return [name for _, name in chunks]


def extract_all_edges(
    sr_path: Path,
    channels: Tuple[int, int, int, int] = (0, 1, 2, 3),
) -> Tuple[Dict[str, object], Dict[int, Tuple[np.ndarray, np.ndarray]], int, int]:
    """流式遍历 .sr 所有分块，提取指定 4 通道的全部边沿下标与方向（+1 上升，-1 下降）。"""
    with zipfile.ZipFile(sr_path, "r") as zf:
        meta_text = zf.read("metadata").decode("utf-8", errors="replace")
        meta = parse_metadata(meta_text)
        unitsize = int(meta["unitsize"])
        if unitsize not in (1, 2, 4):
            raise ValueError(f"暂不支持 unitsize={unitsize}")
        dtype = {1: np.uint8, 2: np.uint16, 4: np.uint32}[unitsize]
        chunks = list_logic_chunks(zf, str(meta["capturefile"]))

        mask = 0
        for ch in channels:
            mask |= 1 << ch

        idx_lists: Dict[int, List[np.ndarray]] = {ch: [] for ch in channels}
        dir_lists: Dict[int, List[np.ndarray]] = {ch: [] for ch in channels}

        offset = 0
        prev_val: Optional[int] = None
        first_val: int = 0

        for cname in chunks:
            raw = zf.read(cname)
            arr = np.frombuffer(raw, dtype=dtype)
            if arr.size == 0:
                continue
            masked = arr & mask
            if prev_val is None:
                first_val = int(masked[0])
                prev_val = first_val

            diff_any = np.empty(masked.size, dtype=bool)
            diff_any[0] = masked[0] != prev_val
            if masked.size > 1:
                diff_any[1:] = masked[1:] != masked[:-1]

            change_pos = np.flatnonzero(diff_any)
            if change_pos.size > 0:
                new_vals = masked[change_pos]
                old_vals = np.empty_like(new_vals)
                if change_pos[0] == 0:
                    old_vals[0] = prev_val
                    if change_pos.size > 1:
                        old_vals[1:] = masked[change_pos[1:] - 1]
                else:
                    old_vals[:] = masked[change_pos - 1]

                xor_vals = old_vals ^ new_vals
                global_pos = change_pos.astype(np.int64) + offset
                for ch in channels:
                    bit = 1 << ch
                    sel = (xor_vals & bit) != 0
                    if np.any(sel):
                        idx_lists[ch].append(global_pos[sel])
                        rising = (new_vals[sel] & bit) != 0
                        dir_lists[ch].append(np.where(rising, 1, -1).astype(np.int8))

            prev_val = int(masked[-1])
            offset += int(masked.size)

    edges: Dict[int, Tuple[np.ndarray, np.ndarray]] = {}
    for ch in channels:
        if idx_lists[ch]:
            edges[ch] = (np.concatenate(idx_lists[ch]), np.concatenate(dir_lists[ch]))
        else:
            edges[ch] = (np.empty(0, dtype=np.int64), np.empty(0, dtype=np.int8))

    return meta, edges, offset, first_val


def extract_zoom_window(
    sr_path: Path,
    meta: Dict[str, object],
    start_sample: int,
    end_sample: int,
) -> np.ndarray:
    """从 .sr 中精确提取一小段原始样本用于波形放大图。"""
    unitsize = int(meta["unitsize"])
    dtype = {1: np.uint8, 2: np.uint16, 4: np.uint32}[unitsize]
    start_sample = max(0, int(start_sample))
    end_sample = max(start_sample + 1, int(end_sample))
    parts = []
    with zipfile.ZipFile(sr_path, "r") as zf:
        chunks = list_logic_chunks(zf, str(meta["capturefile"]))
        offset = 0
        for cname in chunks:
            info = zf.getinfo(cname)
            n = info.file_size // unitsize
            c_start = offset
            c_end = offset + n
            if c_end > start_sample and c_start < end_sample:
                arr = np.frombuffer(zf.read(cname), dtype=dtype)
                s0 = max(0, start_sample - c_start)
                s1 = min(n, end_sample - c_start)
                parts.append(arr[s0:s1].copy())
            offset = c_end
            if offset >= end_sample:
                break
    if not parts:
        return np.empty(0, dtype=dtype)
    return np.concatenate(parts)


def auto_detect_channels(
    edges: Dict[int, Tuple[np.ndarray, np.ndarray]],
    fs: float,
) -> Dict[str, int]:
    """根据边沿特征自动识别 BTN5(wave)/BTN6(pack)/BTN7(rx/btn)/BTN8(ack)。"""
    counts = {ch: int(edges[ch][0].size) for ch in edges}
    ordered = sorted(counts.keys(), key=lambda c: counts[c], reverse=True)
    ch_pack = ordered[0]
    ch_ack = ordered[1]
    rem = ordered[2:]
    c0, c1 = rem[0], rem[1]
    t0, t1 = edges[c0][0], edges[c1][0]
    if t0.size > 0 and t1.size > 0:
        i1 = np.searchsorted(t1, t0)
        v1 = i1 < t1.size
        d01 = np.median((t1[i1[v1]] - t0[v1]) / fs * 1e6) if np.any(v1) else 1e9
        i0 = np.searchsorted(t0, t1)
        v0 = i0 < t0.size
        d10 = np.median((t0[i0[v0]] - t1[v0]) / fs * 1e6) if np.any(v0) else 1e9
        if d01 <= d10:
            ch_wave, ch_rx = c0, c1
        else:
            ch_wave, ch_rx = c1, c0
    else:
        ch_wave, ch_rx = c0, c1
    return {"wave": ch_wave, "pack": ch_pack, "rx": ch_rx, "ack": ch_ack}


def stats_dict(arr: np.ndarray) -> Dict[str, Optional[float]]:
    if arr.size == 0:
        return {
            "count": 0,
            "min": None,
            "mean": None,
            "std": None,
            "p50": None,
            "p90": None,
            "p95": None,
            "p99": None,
            "max": None,
        }
    return {
        "count": int(arr.size),
        "min": float(np.min(arr)),
        "mean": float(np.mean(arr)),
        "std": float(np.std(arr)),
        "p50": float(np.percentile(arr, 50)),
        "p90": float(np.percentile(arr, 90)),
        "p95": float(np.percentile(arr, 95)),
        "p99": float(np.percentile(arr, 99)),
        "max": float(np.max(arr)),
    }


def analyze_capture(
    sr_path: Path,
    out_dir: Path,
    target: str = "stick",
    ch_override: Optional[Dict[str, int]] = None,
) -> Dict[str, object]:
    out_dir.mkdir(parents=True, exist_ok=True)
    meta, edges, total_samples, _ = extract_all_edges(sr_path)
    fs = float(meta["samplerate_hz"])
    duration_s = total_samples / fs

    ch_map = ch_override if ch_override else auto_detect_channels(edges, fs)
    wave_idx, wave_dir = edges[ch_map["wave"]]
    pack_idx, pack_dir = edges[ch_map["pack"]]
    rx_idx, rx_dir = edges[ch_map["rx"]]
    ack_idx, _ = edges[ch_map["ack"]]

    # 1) USB EP1 IN ACK 间隔与 NAK 统计
    ack_dt_us = np.diff(ack_idx) / fs * 1e6 if ack_idx.size > 1 else np.empty(0)
    nominal_period_us = float(np.median(ack_dt_us)) if ack_dt_us.size else 125.0
    std_periods = np.array([125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0])
    snapped_period_us = float(std_periods[np.argmin(np.abs(std_periods - nominal_period_us))])
    nak_thresh_us = snapped_period_us * 1.5
    nak_mask = ack_dt_us > nak_thresh_us
    nak_count = int(np.sum(nak_mask))
    eff_hz = float(1e6 / np.mean(ack_dt_us)) if ack_dt_us.size else 0.0

    # 2) 单帧 CPU+ADC 组包耗时 (pack_rise -> pack_fall)
    p_rises = pack_idx[pack_dir == 1]
    p_falls = pack_idx[pack_dir == -1]
    if p_rises.size > 0 and p_falls.size > 0:
        if p_falls[0] < p_rises[0]:
            p_falls = p_falls[1:]
        n_pack = min(p_rises.size, p_falls.size)
        p_rises = p_rises[:n_pack]
        p_falls = p_falls[:n_pack]
        pack_dur_us = (p_falls - p_rises) / fs * 1e6
    else:
        pack_dur_us = np.empty(0)

    # 3) JIT 提前量 (pack_rise -> 下一次 ACK) 与安全裕量 (pack_fall -> 下一次 ACK)
    if p_rises.size > 0 and ack_idx.size > 0:
        next_ack_i = np.searchsorted(ack_idx, p_rises, side="right")
        valid_p = next_ack_i < ack_idx.size
        p_rises_v = p_rises[valid_p]
        p_falls_v = p_falls[valid_p]
        next_ack_v = ack_idx[next_ack_i[valid_p]]
        jit_lead_us = (next_ack_v - p_rises_v) / fs * 1e6
        pack_margin_us = (next_ack_v - p_falls_v) / fs * 1e6
        normal_p = jit_lead_us < (snapped_period_us * 5.0)
        p_times_s = p_rises_v[normal_p] / fs
        jit_lead_us = jit_lead_us[normal_p]
        pack_margin_us = pack_margin_us[normal_p]
        pack_dur_v_us = pack_dur_us[valid_p][normal_p]
    else:
        p_times_s = np.empty(0)
        jit_lead_us = np.empty(0)
        pack_margin_us = np.empty(0)
        pack_dur_v_us = np.empty(0)

    # 4) 端到端延迟 (BTN5 wave 边沿 -> 同方向 BTN7 rx/btn 边沿)
    #    匹配窗口上限取 max(4 * snapped_period_us, 8000 us)，兼容开启对称消抖时的长延迟对比
    max_match_samples = int(max(4.0 * snapped_period_us, 8000.0) * 1e-6 * fs)
    e2e_rows = []
    e2e_us_list = []
    e2e_rise_us = []
    e2e_fall_us = []
    e2e_t_s = []
    e2e_wave_samples = []

    for w_s, w_d in zip(wave_idx, wave_dir):
        pos = int(np.searchsorted(rx_idx, w_s, side="left"))
        matched_rx = None
        while pos < rx_idx.size and (rx_idx[pos] - w_s) <= max_match_samples:
            if rx_dir[pos] == w_d:
                matched_rx = int(rx_idx[pos])
                break
            pos += 1
        if matched_rx is None:
            continue
        dt_us = (matched_rx - int(w_s)) / fs * 1e6
        pi = int(np.searchsorted(p_rises, w_s, side="left"))
        p_lead = float((matched_rx - int(p_rises[pi])) / fs * 1e6) if pi < p_rises.size and p_rises[pi] <= matched_rx else float("nan")
        p_dur = float(pack_dur_us[pi]) if pi < pack_dur_us.size and p_rises[pi] <= matched_rx else float("nan")
        if target == "button":
            # PE1 低电平有效：PD5 下降沿 = R3 按下 (PRESS)，PD5 上升沿 = R3 松开 (RELEASE)
            edge_label = "RELEASE" if w_d == 1 else "PRESS"
        else:
            edge_label = "RISE" if w_d == 1 else "FALL"
        e2e_rows.append((float(w_s / fs), edge_label, dt_us, p_lead, p_dur))
        e2e_us_list.append(dt_us)
        e2e_t_s.append(float(w_s / fs))
        e2e_wave_samples.append(int(w_s))
        if w_d == 1:
            e2e_rise_us.append(dt_us)
        else:
            e2e_fall_us.append(dt_us)

    e2e_arr = np.array(e2e_us_list, dtype=np.float64)
    e2e_rise_arr = np.array(e2e_rise_us, dtype=np.float64)
    e2e_fall_arr = np.array(e2e_fall_us, dtype=np.float64)
    e2e_t_arr = np.array(e2e_t_s, dtype=np.float64)

    # 5) 选取一条接近中位数延迟的典型阶跃事件，提取波形用于放大图
    zoom_span_us = max(4.0 * snapped_period_us, 450.0)
    zoom_half = int(zoom_span_us * 0.5e-6 * fs)
    zoom_raw = np.empty(0, dtype=np.uint8)
    zoom_center_rel_us = 0.0
    zoom_e2e_us = 0.0
    if e2e_arr.size > 0:
        med = float(np.median(e2e_arr))
        best_i = int(np.argmin(np.abs(e2e_arr - med)))
        center_s = e2e_wave_samples[best_i]
        z0 = max(0, center_s - zoom_half // 2)
        z1 = min(total_samples, center_s + int(zoom_half * 1.5))
        zoom_raw = extract_zoom_window(sr_path, meta, z0, z1)
        zoom_center_rel_us = float((center_s - z0) / fs * 1e6)
        zoom_e2e_us = float(e2e_arr[best_i])

    jit_lead_p50 = float(np.percentile(jit_lead_us, 50)) if jit_lead_us.size else 0.0
    inferred_mode = "JIT 极速晚装填" if jit_lead_p50 < (snapped_period_us * 0.65) else "兼容模式（立即装填）"

    e2e_section: Dict[str, object] = {
        "all": stats_dict(e2e_arr),
        "rising": stats_dict(e2e_rise_arr),
        "falling": stats_dict(e2e_fall_arr),
    }
    if target == "button":
        e2e_section["press_falling"] = stats_dict(e2e_fall_arr)
        e2e_section["release_rising"] = stats_dict(e2e_rise_arr)

    diagnostics: List[str] = []
    if wave_idx.size == 0:
        diagnostics.append(f"警告：激励通道 D{ch_map['wave']} (BTN5/PD5) 边沿数为 0，请检查探针接线与 LAT_PROBE_ENABLE=1 固件是否已烧录。")
    if rx_idx.size == 0:
        diagnostics.append(f"警告：响应通道 D{ch_map['rx']} (BTN7/PD7) 边沿数为 0，请检查激励飞线（按键测 PD5->PE1，摇杆测 PD5->PA6）与 LAT_PROBE_TARGET 配置。")
    if target == "button" and e2e_arr.size > 0:
        min_v = float(np.min(e2e_arr))
        if min_v > 2000.0:
            diagnostics.append(f"提示：检测到最小端到端延迟 {min_v:.1f} μs (>2 ms)，当前固件可能仍在使用对称延迟消抖而非急切消抖。")

    summary = {
        "source_file": str(sr_path),
        "capture_name": sr_path.stem,
        "target": target,
        "samplerate_hz": fs,
        "total_samples": total_samples,
        "duration_s": round(duration_s, 4),
        "channels": ch_map,
        "edge_counts": {k: int(edges[v][0].size) for k, v in ch_map.items()},
        "nominal_period_us": snapped_period_us,
        "inferred_mode": inferred_mode,
        "diagnostics": diagnostics,
        "usb_ack": {
            "total_acks": int(ack_idx.size),
            "effective_hz": round(eff_hz, 2),
            "nak_threshold_us": nak_thresh_us,
            "nak_count": nak_count,
            "nak_rate_pct": round(100.0 * nak_count / max(1, ack_dt_us.size), 5),
            "interval_us": stats_dict(ack_dt_us),
        },
        "e2e_latency_us": e2e_section,
        "jit_lead_us": stats_dict(jit_lead_us),
        "pack_margin_us": stats_dict(pack_margin_us),
        "cpu_pack_us": stats_dict(pack_dur_v_us),
    }

    (out_dir / "summary.json").write_text(
        json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8"
    )

    with (out_dir / "e2e_events.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["t_wave_s", "edge_dir", "e2e_us", "jit_lead_us", "cpu_pack_us"])
        for row in e2e_rows:
            w.writerow([f"{row[0]:.6f}", row[1], f"{row[2]:.3f}", f"{row[3]:.3f}", f"{row[4]:.3f}"])

    ack_t_s = ack_idx[1:] / fs if ack_idx.size > 1 else np.empty(0)
    np.savez_compressed(
        out_dir / "frame_metrics.npz",
        e2e_t_s=e2e_t_arr,
        e2e_us=e2e_arr,
        e2e_rise_us=e2e_rise_arr,
        e2e_fall_us=e2e_fall_arr,
        p_times_s=p_times_s,
        jit_lead_us=jit_lead_us,
        pack_margin_us=pack_margin_us,
        cpu_pack_us=pack_dur_v_us,
        ack_t_s=ack_t_s,
        ack_dt_us=ack_dt_us,
        zoom_raw=zoom_raw,
        zoom_fs=np.array([fs], dtype=np.float64),
        zoom_center_rel_us=np.array([zoom_center_rel_us], dtype=np.float64),
        zoom_e2e_us=np.array([zoom_e2e_us], dtype=np.float64),
        ch_order=np.array([ch_map["wave"], ch_map["pack"], ch_map["rx"], ch_map["ack"]], dtype=np.int32),
    )

    s_e2e = summary["e2e_latency_us"]["all"]
    s_jit = summary["jit_lead_us"]
    s_mgn = summary["pack_margin_us"]
    s_cpu = summary["cpu_pack_us"]
    s_ack = summary["usb_ack"]

    def fmt(v: Optional[float], unit: str = "μs") -> str:
        return "-" if v is None else f"{v:.2f} {unit}"

    target_cn = "按键 (R3/PE1)" if target == "button" else "摇杆 (RX/PA6)"
    ch7_label = "BTN7(ACK-R3)" if target == "button" else "BTN7(ACK-RX)"
    edge_line = (
        f"- 按下（`PD5↓`）vs 松开（`PD5↑`）端到端平均延迟：按下 `{fmt(summary['e2e_latency_us']['falling']['mean'])}` / 松开 `{fmt(summary['e2e_latency_us']['rising']['mean'])}`"
        if target == "button"
        else f"- 上升沿 vs 下降沿端到端平均延迟：上升沿 `{fmt(summary['e2e_latency_us']['rising']['mean'])}` / 下降沿 `{fmt(summary['e2e_latency_us']['falling']['mean'])}`"
    )
    diag_md = "\n".join(f"> ⚠️ {d}" for d in diagnostics)
    if diag_md:
        diag_md = "\n## 诊断警告\n\n" + diag_md + "\n"

    md = f"""# {target_cn}端到端延迟逻辑分析仪报告 — `{sr_path.stem}`

- **原始文件**：`{sr_path}`
- **测试目标**：`{target}`（{target_cn}）
- **采样率 / 时长**：`{fs/1e6:.1f} MHz` / `{duration_s:.3f} s`（`{total_samples:,}` 点）
- **通道识别**：`BTN5(方波)=D{ch_map['wave']}` · `BTN6(组包)=D{ch_map['pack']}` · `{ch7_label}=D{ch_map['rx']}` · `BTN8(ACK节拍)=D{ch_map['ack']}`
- **识别模式**：**{inferred_mode}**（标称 USB 周期 `{snapped_period_us:.0f} μs`，实测平均 `{s_ack['effective_hz']:.2f} Hz`）
{diag_md}
## 核心指标汇总

| 指标 | 样本数 | 最小值 | 平均值 | 中位数 (P50) | P95 | P99 | 最大值 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **端到端延迟 (`PD5 → PD7`)** | {s_e2e['count']} | {fmt(s_e2e['min'])} | **{fmt(s_e2e['mean'])}** | {fmt(s_e2e['p50'])} | {fmt(s_e2e['p95'])} | {fmt(s_e2e['p99'])} | {fmt(s_e2e['max'])} |
| **JIT 采样提前量 (`PD6↑ → ACK`)** | {s_jit['count']} | {fmt(s_jit['min'])} | **{fmt(s_jit['mean'])}** | {fmt(s_jit['p50'])} | {fmt(s_jit['p95'])} | {fmt(s_jit['p99'])} | {fmt(s_jit['max'])} |
| **装填完成到 ACK 裕量 (`PD6↓ → ACK`)** | {s_mgn['count']} | {fmt(s_mgn['min'])} | {fmt(s_mgn['mean'])} | {fmt(s_mgn['p50'])} | {fmt(s_mgn['p95'])} | {fmt(s_mgn['p99'])} | {fmt(s_mgn['max'])} |
| **单帧 CPU+ADC 耗时 (`PD6↑ → PD6↓`)** | {s_cpu['count']} | {fmt(s_cpu['min'])} | {fmt(s_cpu['mean'])} | {fmt(s_cpu['p50'])} | {fmt(s_cpu['p95'])} | {fmt(s_cpu['p99'])} | {fmt(s_cpu['max'])} |
| **USB EP1 IN ACK 间隔 (`PB3`)** | {s_ack['interval_us']['count']} | {fmt(s_ack['interval_us']['min'])} | {fmt(s_ack['interval_us']['mean'])} | {fmt(s_ack['interval_us']['p50'])} | {fmt(s_ack['interval_us']['p95'])} | {fmt(s_ack['interval_us']['p99'])} | {fmt(s_ack['interval_us']['max'])} |

## USB 稳定性与边沿对称性

- 总 EP1 IN ACK 帧数：**`{s_ack['total_acks']:,}`**
- 实测有效回报率：**`{s_ack['effective_hz']:.2f} Hz`**
- 疑似 NAK / 跳帧次数（间隔 > `{nak_thresh_us:.1f} μs`）：**`{nak_count}` 次**（占比 **`{s_ack['nak_rate_pct']:.4f}%`**）
{edge_line}
"""
    (out_dir / "report.md").write_text(md, encoding="utf-8")
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description="分析 CH32V307 延迟探针 .sr 采集文件（支持摇杆与按键）")
    ap.add_argument("sr_file", type=Path, help="输入的 .sr 文件路径")
    ap.add_argument("-t", "--target", choices=["stick", "button"], default="stick", help="测试目标：stick(摇杆RX) 或 button(按键R3)")
    ap.add_argument("-o", "--out-dir", type=Path, default=None, help="输出目录（默认与 .sr 同名文件夹）")
    ap.add_argument("--wave", type=int, default=None, help="手动指定 BTN5(方波) 通道号 (0-3)")
    ap.add_argument("--pack", type=int, default=None, help="手动指定 BTN6(组包窗口) 通道号 (0-3)")
    ap.add_argument("--rx", type=int, default=None, help="手动指定 BTN7(ACK锁存输出) 通道号 (0-3)")
    ap.add_argument("--ack", type=int, default=None, help="手动指定 BTN8(ACK翻转) 通道号 (0-3)")
    args = ap.parse_args()

    sr_path: Path = args.sr_file.resolve()
    if not sr_path.exists():
        print(f"错误：找不到文件 {sr_path}", file=sys.stderr)
        return 1

    out_dir = args.out_dir.resolve() if args.out_dir else (sr_path.parent / sr_path.stem)
    ch_override = None
    if None not in (args.wave, args.pack, args.rx, args.ack):
        ch_override = {"wave": args.wave, "pack": args.pack, "rx": args.rx, "ack": args.ack}

    summary = analyze_capture(sr_path, out_dir, target=args.target, ch_override=ch_override)
    print(f"[OK] 分析完成 ({args.target}) -> {out_dir}")
    print(f"     模式判定 : {summary['inferred_mode']} ({summary['usb_ack']['effective_hz']} Hz, NAK={summary['usb_ack']['nak_count']})")
    e2e = summary["e2e_latency_us"]["all"]
    jit = summary["jit_lead_us"]
    cpu = summary["cpu_pack_us"]
    if e2e["count"] > 0:
        print(f"     端到端延迟: min={e2e['min']:.2f} / mean={e2e['mean']:.2f} / p50={e2e['p50']:.2f} / p99={e2e['p99']:.2f} / max={e2e['max']:.2f} us (n={e2e['count']})")
    else:
        print("     端到端延迟: 无有效跳变匹配 (n=0)")
    if jit["count"] > 0:
        print(f"     JIT提前量 : mean={jit['mean']:.2f} / p50={jit['p50']:.2f} / min={jit['min']:.2f} us")
    if cpu["count"] > 0:
        print(f"     CPU+ADC  : mean={cpu['mean']:.2f} / p99={cpu['p99']:.2f} / max={cpu['max']:.2f} us")
    for d in summary.get("diagnostics", []):
        print(f"     [WARN] {d}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
