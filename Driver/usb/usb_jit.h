/********************************** (C) COPYRIGHT *******************************
* File Name          : usb_jit.h
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/12/01
* Description        : EP1 IN ACK 数字锁相环（PLL）+ TIM4 单脉冲晚装填（JIT）接口
*
*   设计要点：
*     - CH32V307 USBHS 设备模式不产生每微帧 SOF 中断，本模块直接以 1MHz TIM2->CNT
*       对 EP1 IN ACK 做最小相位数字锁相，预测下一次主机 IN 令牌时刻，在令牌到达前
*       MARGIN 微秒由 TIM4 单脉冲唤醒主循环触发双 ADC 采样并装填端点。
*     - 开关归属独立配置层（Group 15: jit_enable），支持运行时随配置槽位无缝切换：
*       关闭时自动停用 TIM4、不产生任何 TIM4 中断，主循环直接退回立即装填（兼容模式）。
*********************************************************************************/

#ifndef USB_JIT_H
#define USB_JIT_H

#include <stdbool.h>
#include <stdint.h>

//--------------------------------------------------------------------+
// 参数常量
//--------------------------------------------------------------------+
#define USB_JIT_8K_MARGIN_US        36u     // 8kHz 默认/下限裕量：~12.5us CPU + ~23.5us 抗 xHCI 抖动余量
#define USB_JIT_8K_MAX_MARGIN_US    95u     // 8kHz AIMD 防 NAK 裕量上限（最差仍保留 30us 延迟，死保 8kHz 不掉档）
#define USB_JIT_LOW_MARGIN_US       36u     // 4kHz~250Hz 晚装填裕量
#define USB_JIT_TIM4_PSC            143u    // APB1 定时器时钟 144MHz / 144 = 1MHz（1 tick = 1us）

//--------------------------------------------------------------------+
// 诊断快照结构体（供 MSP 0x1E 与调试日志统一读取）
//--------------------------------------------------------------------+
typedef struct {
    uint8_t  enabled;        // 当前槽位是否开启 JIT（0/1）
    uint8_t  locked;         // 数字 PLL 当前是否已锁相（0/1）
    uint16_t period_us;      // 当前锁定的轮询周期（125 ~ 4000 us）
    uint16_t margin_us;      // 当前 8kHz AIMD 裕量（36 ~ 95 us）
    uint16_t last_delay_us;  // 最近一次 TIM4 晚装填延迟（us）
    uint32_t fire_count;     // TIM4 正常到期唤醒次数
    uint32_t miss_count;     // ACK 极度晚到触发直通补帧次数
    uint32_t nak_count;      // 8kHz 疑似单微帧 NAK 累计次数
} UsbJitDiag;

//--------------------------------------------------------------------+
// 公共接口
//--------------------------------------------------------------------+

//初始化 TIM4 单脉冲时基与 TIM4_IRQn（不启动计数器；须在 tusb_init 之前调用）
void usb_jit_init(void);

//EP1 IN 完成钩子：仅在 HID 模式且 JIT 开启时更新 PLL 并启动 TIM4（USBHS ISR 内调用）
void usb_jit_on_ep1_in_complete(void);

//主循环门控：JIT 关闭或未锁相时直通，锁相后仅在 TIM4 到期时为真
bool usb_jit_is_due(void);

//消费到期标志（主循环在真正抓样组包前调用）
void usb_jit_consume_due(void);

//原子读取诊断快照
void usb_jit_get_diag(UsbJitDiag *out);

#endif //USB_JIT_H
