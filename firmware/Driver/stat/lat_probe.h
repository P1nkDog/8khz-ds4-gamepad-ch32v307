/********************************** (C) COPYRIGHT *******************************
* File Name          : lat_probe.h
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/12/01
* Description        : 逻辑分析仪端到端延迟探针（复用 BTN5~BTN8 引脚）
*
*   引脚分配（v0.2.0 正式版 PCB 扩展键）：
*     - BTN5 (PD5) : 异步矩形波激励输出（半周期 10037us，可飞线经限流电阻接 PA6/RX）
*     - BTN6 (PD6) : 高电平 = gamepad_process() + ds4_process() 执行窗口
*                    （上升沿 = 双 ADC 触发时刻；下降沿 = EP1 IN 装填完成）
*     - BTN7 (PD7) : 在 EP1 IN ACK 时刻锁存并输出"刚被主机取走的报文"中 RX 的高低态
*                    （与 PD5 同相：PD5 边沿 -> PD7 边沿 = 物理电压变化到主机 ACK 端到端延迟）
*     - BTN8 (PB3) : 每次 EP1 IN ACK 翻转一次电平（直接显示主机 IN 令牌节拍与是否 NAK）
*
*   关闭方式：将 LAT_PROBE_ENABLE 置 0 即完全编译消除，BTN5~BTN8 恢复普通按键输入。
*********************************************************************************/

#ifndef LAT_PROBE_H
#define LAT_PROBE_H

#include <stdint.h>

// 1 = 开启探针（占用 PD5/PD6/PD7/PB3 为推挽输出）；0 = 关闭（零代码开销，默认关闭）
#ifndef LAT_PROBE_ENABLE
#define LAT_PROBE_ENABLE 0
#endif

// 探针监控目标一键切换：
//   LAT_PROBE_TARGET_STICK  (0): 测右摇杆 RX（PD5 经限流电阻接 PA6 -> s_report.rightStickX）
//   LAT_PROBE_TARGET_BUTTON (1): 测 R3 按键（PE1 低电平有效 -> s_report.buttonR3）
//   注意：按键测试时短接 PD5 -> PE1，测试期间切勿手动按下 R3，避免 PD5 推挽高电平对地短路！
#define LAT_PROBE_TARGET_STICK   0
#define LAT_PROBE_TARGET_BUTTON  1

#ifndef LAT_PROBE_TARGET
#define LAT_PROBE_TARGET LAT_PROBE_TARGET_STICK
#endif

// 矩形波半周期（微秒）：取质数 10037us（~49.8Hz），与 125us/1000us USB 节拍异步，
// 可自动扫遍帧内全部相位，测出真实的最小/平均/最大端到端延迟分布。
#define LAT_PROBE_WAVE_HALF_PERIOD_US  10037u

#if LAT_PROBE_ENABLE

// 初始化 PD5/PD6/PD7/PB3 为 50MHz 推挽输出（须在 gamepad_init() 之后调用）
void lat_probe_init(void);

// 主循环周期调用：驱动 BTN5 (PD5) 异步矩形波翻转
void lat_probe_tick(void);

// 帧入口（双 ADC 触发前）拉高 BTN6 (PD6)
void lat_probe_pack_begin(void);

// EP1 IN 装填完成后拉低 BTN6 (PD6)，并登记本次装填报文的 rightStickX 字节
void lat_probe_pack_end(uint8_t report_rx_u8);

// USBHS ISR 收到 EP1 IN ACK 时调用：翻转 BTN8 (PB3) 并把已提交的 RX 态锁存输出到 BTN7 (PD7)
void lat_probe_on_ep1_in_ack(void);

#define LAT_PROBE_INIT()               lat_probe_init()
#define LAT_PROBE_TICK()               lat_probe_tick()
#define LAT_PROBE_PACK_BEGIN()         lat_probe_pack_begin()
#define LAT_PROBE_PACK_END(rx_u8)      lat_probe_pack_end((rx_u8))
#define LAT_PROBE_ON_EP1_IN_ACK()      lat_probe_on_ep1_in_ack()

#else

#define LAT_PROBE_INIT()               ((void)0)
#define LAT_PROBE_TICK()               ((void)0)
#define LAT_PROBE_PACK_BEGIN()         ((void)0)
#define LAT_PROBE_PACK_END(rx_u8)      ((void)(rx_u8))
#define LAT_PROBE_ON_EP1_IN_ACK()      ((void)0)

#endif // LAT_PROBE_ENABLE

#endif // LAT_PROBE_H
