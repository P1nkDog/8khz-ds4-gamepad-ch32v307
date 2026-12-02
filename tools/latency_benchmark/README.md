# CH32V307 8kHz DS4 端到端延迟逻辑分析仪测试工具集 (`tools/latency_benchmark/`)

本工具集用于配合固件探针（`firmware/Driver/stat/lat_probe.h`）与 **CH32H417WEU6 USB 3.0 逻辑分析仪**（配套逻辑分析仪仓库：[P1nkDog/U3LogicAnalyzer-WEU6](https://github.com/P1nkDog/U3LogicAnalyzer-WEU6)），自动化完成 **摇杆（RX）** 与 **按键（R3）** 的端到端延迟采集、流式 `.sr` 解析、中文报告输出与高分辨率出图。

---

## 1. 固件探针与 4 通道接线

在 `firmware/Driver/stat/lat_probe.h` 中开启 `#define LAT_PROBE_ENABLE 1`，并通过 `LAT_PROBE_TARGET` 切换测试目标：

| 逻辑通道 | MCU 引脚 | 信号含义 | 关键用途 |
| --- | --- | --- | --- |
| `D0` | `PD5` (`BTN5`) | 异步矩形波激励（半周期 `10037 μs` ≈ 49.8 Hz） | **物理跳变起点 `t0`**（测摇杆：经限流电阻接 `PA6`；测按键：短接 `PE1`，期间勿手动按 R3） |
| `D1` | `PD6` (`BTN6`) | 高电平 = `gamepad_process() + ds4_process()` 执行窗口 | 上升沿 = 采样起点；脉宽 = 单帧 CPU+ADC 耗时 |
| `D2` | `PD7` (`BTN7`) | `EP1 IN ACK` 时刻锁存输出本帧报文的 `RX` 或 `R3` 状态（与 `PD5` 同相） | **`PD5` 边沿 → `PD7` 边沿 = 完整端到端延迟** |
| `D3` | `PB3` (`BTN8`) | 每次 `EP1 IN ACK` 翻转一次电平 | 相邻边沿间距 = 主机真实轮询周期（8kHz = 125 μs），检测 NAK |

> **按键模式极性说明（`LAT_PROBE_TARGET_BUTTON`）**：`PE1`（R3）为低电平有效，因此 `PD5` 下降沿（`HIGH → LOW`）对应 **按键按下（Press）**，`PD5` 上升沿（`LOW → HIGH`）对应 **按键松开（Release）**。

---

## 2. 脚本清单

| 文件 | 作用 |
| --- | --- |
| `capture_la.py` | 调用 `u3la-engine.exe` 一键采集 4 通道 `.sr`（默认 100 MHz / 10 s / 1.65 V 阈值），落盘至 `tools/local/captures/` |
| `analyze_sr.py` | 流式解析 `.sr`，支持 `--target stick` / `--target button`，生成 `summary.json`、`report.md`、`e2e_events.csv`、`frame_metrics.npz` |
| `plot_report.py` | 读取结果目录生成 4 张高分辨率 PNG（分布与 CDF、全程时间序列、USB ACK 与裕量、4 通道局部放大波形） |
| `compare_runs.py` | 横向对比多组结果目录，输出 Markdown 汇总表与 CDF/箱线对比图 |

---

## 3. 快速使用

### 3.1 一键采集（4 通道 100 MHz 10 s）
```powershell
python tools/latency_benchmark/capture_la.py --name button_r3_8k_jit --samplerate 100M --duration-ms 10000 --threshold-v 1.65
```

### 3.2 分析按键延迟并出图
```powershell
python tools/latency_benchmark/analyze_sr.py tools/local/captures/button_r3_8k_jit.sr --target button
python tools/latency_benchmark/plot_report.py tools/local/captures/button_r3_8k_jit
```

### 3.3 分析摇杆延迟并出图
```powershell
python tools/latency_benchmark/analyze_sr.py tools/local/captures/stick_rx_8k_jit.sr --target stick
python tools/latency_benchmark/plot_report.py tools/local/captures/stick_rx_8k_jit
```

### 3.4 多组对比
```powershell
python tools/latency_benchmark/compare_runs.py `
  tools/local/captures/button_r3_8k_jit `
  tools/local/captures/stick_rx_8k_jit `
  -o tools/local/captures/comparison.png
```
