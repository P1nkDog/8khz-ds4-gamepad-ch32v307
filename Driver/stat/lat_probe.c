/********************************** (C) COPYRIGHT *******************************
* File Name          : lat_probe.c
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/12/01
* Description        : 逻辑分析仪端到端延迟探针实现（BTN5~BTN8）
*********************************************************************************/

#include "lat_probe.h"

#if LAT_PROBE_ENABLE

#include <stdbool.h>
#include "ch32v30x.h"
#include "us_timer.h"

//--------------------------------------------------------------------+
// 引脚宏（直接操作 BSHR/BCR，单周期置位/清零，几乎零延迟）
//   BTN5 = PD5（矩形波激励 -> 飞线接 PA6/RX）
//   BTN6 = PD6（采样+组包窗口）
//   BTN7 = PD7（EP1 IN ACK 锁存的报文 RX 状态，与 PD5 同相）
//   BTN8 = PB3（EP1 IN ACK 节拍翻转）
//--------------------------------------------------------------------+
#define PROBE_WAVE_SET()     (GPIOD->BSHR = GPIO_Pin_5)
#define PROBE_WAVE_CLR()     (GPIOD->BCR  = GPIO_Pin_5)

#define PROBE_PACK_SET()     (GPIOD->BSHR = GPIO_Pin_6)
#define PROBE_PACK_CLR()     (GPIOD->BCR  = GPIO_Pin_6)

#define PROBE_ACK_RX_SET()   (GPIOD->BSHR = GPIO_Pin_7)
#define PROBE_ACK_RX_CLR()   (GPIOD->BCR  = GPIO_Pin_7)

#define PROBE_ACK_TGL_SET()  (GPIOB->BSHR = GPIO_Pin_3)
#define PROBE_ACK_TGL_CLR()  (GPIOB->BCR  = GPIO_Pin_3)

//--------------------------------------------------------------------+
// 状态
//--------------------------------------------------------------------+
static uint32_t          s_wave_last_us;
static bool              s_wave_high;
static volatile uint8_t  s_pending_rx_high;  // 本次已装填进 EP1 IN 的报文对应 PD5 是否为高
static volatile bool     s_ack_tgl_high;

//--------------------------------------------------------------------+
// 公共接口
//--------------------------------------------------------------------+

//初始化 PD5/PD6/PD7/PB3 为 50MHz 推挽输出
void lat_probe_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_AFIO | RCC_APB2Periph_GPIOB | RCC_APB2Periph_GPIOD, ENABLE);

    //确保 JTAG 已关闭，PB3 可作为普通推挽输出（SWD 保留）
    AFIO->PCFR1 = (AFIO->PCFR1 & ~AFIO_PCFR1_SWJ_CFG) | AFIO_PCFR1_SWJ_CFG_JTAGDISABLE;

    gpio.GPIO_Pin   = GPIO_Pin_5 | GPIO_Pin_6 | GPIO_Pin_7;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_Mode  = GPIO_Mode_Out_PP;
    GPIO_Init(GPIOD, &gpio);

    gpio.GPIO_Pin   = GPIO_Pin_3;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_Mode  = GPIO_Mode_Out_PP;
    GPIO_Init(GPIOB, &gpio);

    PROBE_WAVE_CLR();
    PROBE_PACK_CLR();
    PROBE_ACK_RX_CLR();
    PROBE_ACK_TGL_CLR();

    s_wave_last_us    = micros();
    s_wave_high       = false;
    s_pending_rx_high = 0u;
    s_ack_tgl_high    = false;
}

//主循环驱动 BTN5 (PD5) 异步矩形波翻转
void lat_probe_tick(void)
{
    uint32_t now = micros();
    if ((uint32_t)(now - s_wave_last_us) >= LAT_PROBE_WAVE_HALF_PERIOD_US)
    {
        s_wave_last_us += LAT_PROBE_WAVE_HALF_PERIOD_US;
        // 防止长时间阻塞后追赶连翻
        if ((uint32_t)(now - s_wave_last_us) >= LAT_PROBE_WAVE_HALF_PERIOD_US)
        {
            s_wave_last_us = now;
        }
        s_wave_high = !s_wave_high;
        if (s_wave_high)
        {
            PROBE_WAVE_SET();
        }
        else
        {
            PROBE_WAVE_CLR();
        }
    }
}

//采样与组包开始：拉高 BTN6 (PD6)
void lat_probe_pack_begin(void)
{
    PROBE_PACK_SET();
}

//装填完成：登记报文 RX 状态并拉低 BTN6 (PD6)
//  注意：RX 在 joystick.c 里做了硬件取反（v = 4095 - v），
//  因此 PD5=高(3.3V, ADC≈4095) -> rightStickX ≈ 0 (< 128)，
//  PD5=低(0V,   ADC≈0)    -> rightStickX ≈ 255 (>= 128)。
//  这里取 (report_rx_u8 < 128) 使 BTN7 (PD7) 与 BTN5 (PD5) 保持同相，方便逻辑分析仪直接读差值。
void lat_probe_pack_end(uint8_t report_rx_u8)
{
    s_pending_rx_high = (report_rx_u8 < 128u) ? 1u : 0u;
    PROBE_PACK_CLR();
}

//EP1 IN ACK 中断钩子：翻转 BTN8 (PB3) 并在 BTN7 (PD7) 输出刚被主机取走报文的 RX 状态
void lat_probe_on_ep1_in_ack(void)
{
    if (s_pending_rx_high != 0u)
    {
        PROBE_ACK_RX_SET();
    }
    else
    {
        PROBE_ACK_RX_CLR();
    }

    s_ack_tgl_high = !s_ack_tgl_high;
    if (s_ack_tgl_high)
    {
        PROBE_ACK_TGL_SET();
    }
    else
    {
        PROBE_ACK_TGL_CLR();
    }
}

#else

typedef int lat_probe_disabled_t;

#endif // LAT_PROBE_ENABLE
