/********************************** (C) COPYRIGHT *******************************
* File Name          : usb_jit.c
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/12/01
* Description        : EP1 IN ACK 数字锁相环（PLL）+ TIM4 单脉冲晚装填（JIT）实现
*********************************************************************************/

#include "usb_jit.h"

#include "ch32v30x.h"
#include "config.h"
#include "tusb.h"

//--------------------------------------------------------------------+
// 参数
//--------------------------------------------------------------------+

//最小/最大轮询周期（8kHz = 125us，250Hz = 4000us）
#define USB_JIT_MIN_PERIOD_US       125u
#define USB_JIT_MAX_PERIOD_US       4000u

//退锁看门狗额外宽限时间（us）：超过 period + 2000us 且 TIM4 空闲时自动退锁回直通
#define USB_JIT_WATCHDOG_EXTRA_US   2000u

//8kHz AIMD 自适应防 NAK 裕量参数：
//  - 相邻 ACK 间隔落入 [180, 600]us（覆盖连续 1~3 个微帧 NAK）判为疑似 NAK；
//  - 仅正常单微帧间隔（dt < 180us）允许累计干净帧，超大间隔（dt > 600us）与晚到补帧均清零干净计数；
//  - 1 秒（8000 帧）窗口内累计 >= 3 次触发快退 +8us（过滤 Windows 偶发单次跳帧）；
//  - 连续 10 秒（80000 帧）0 次异常且高于默认 36us 时慢进 -2us 试探收紧。
#define USB_JIT_8K_NAK_DT_MIN_US    180u
#define USB_JIT_8K_NAK_DT_MAX_US    600u
#define USB_JIT_8K_NAK_WIN_FRAMES   8000u
#define USB_JIT_8K_NAK_THRESHOLD    3u
#define USB_JIT_8K_MARGIN_STEP_UP   8u
#define USB_JIT_8K_MARGIN_STEP_DOWN 2u
#define USB_JIT_8K_CLEAN_FRAMES     80000u

//--------------------------------------------------------------------+
// 状态
//--------------------------------------------------------------------+

static volatile bool     s_locked;
static volatile bool     s_pack_due;

static volatile uint16_t s_anchor_us;
static volatile uint16_t s_last_ack_us;
static volatile uint16_t s_locked_period_us;
static volatile uint16_t s_relax_cnt;
static volatile uint16_t s_last_delay_us;

//8kHz AIMD 自适应防 NAK 裕量状态
static volatile uint16_t s_8k_margin_us;
static volatile uint16_t s_8k_win_frames;
static volatile uint8_t  s_8k_win_naks;
static volatile uint32_t s_8k_clean_frames;
static volatile uint32_t s_8k_nak_total;

//诊断计数
static volatile uint32_t s_jit_fire_count;
static volatile uint32_t s_jit_late_miss_count;

//--------------------------------------------------------------------+
// 临界区原语（保存并恢复 MIE，支持嵌套）
//--------------------------------------------------------------------+

static inline uint32_t jit_irq_save(void)
{
    uint32_t mstatus;
    __asm volatile ("csrrci %0, 0x800, 0x8" : "=r"(mstatus) : : "memory");
    return mstatus;
}

static inline void jit_irq_restore(uint32_t mstatus)
{
    if ((mstatus & 0x8u) != 0u)
    {
        __asm volatile ("csrsi 0x800, 0x8" : : : "memory");
    }
}

//--------------------------------------------------------------------+
// 内部辅助
//--------------------------------------------------------------------+

//在已关中断或 ISR 上下文内停用 TIM4 并复位锁相状态（切换回兼容模式时零残留）
static inline void usb_jit_disarm_locked(void)
{
    TIM_Cmd(TIM4, DISABLE);
    TIM_ClearFlag(TIM4, TIM_FLAG_Update);
    s_locked        = false;
    s_pack_due      = false;
    s_last_delay_us = 0u;
    s_relax_cnt     = 0u;
}

//启动 TIM4 单脉冲（delay_us >= 2）
static inline void usb_jit_arm_tim4(uint16_t delay_us)
{
    if (delay_us < 2u)
    {
        delay_us = 2u;
    }
    TIM_Cmd(TIM4, DISABLE);
    TIM_ClearFlag(TIM4, TIM_FLAG_Update);
    TIM_SetAutoreload(TIM4, (uint16_t)(delay_us - 1u));
    TIM4->CNT = 0u;
    TIM_Cmd(TIM4, ENABLE);
}

//--------------------------------------------------------------------+
// 初始化
//--------------------------------------------------------------------+

//初始化 TIM4 单脉冲时基与 TIM4_IRQn（不启动计数器）
void usb_jit_init(void)
{
    TIM_TimeBaseInitTypeDef tim_init = {0};
    NVIC_InitTypeDef nvic_init = {0};

    s_locked              = false;
    s_pack_due            = false;
    s_anchor_us           = 0u;
    s_last_ack_us         = 0u;
    s_locked_period_us    = USB_JIT_MIN_PERIOD_US;
    s_relax_cnt           = 0u;
    s_last_delay_us       = 0u;
    s_8k_margin_us        = USB_JIT_8K_MARGIN_US;
    s_8k_win_frames       = 0u;
    s_8k_win_naks         = 0u;
    s_8k_clean_frames     = 0u;
    s_8k_nak_total        = 0u;
    s_jit_fire_count      = 0u;
    s_jit_late_miss_count = 0u;

    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM4, ENABLE);

    //按时钟树动态计算 1MHz 预分频：TIM4 时钟 = PCLK1 × (APB1 分频≠1 时 ×2)
    RCC_ClocksTypeDef clks;
    RCC_GetClocksFreq(&clks);
    uint32_t tim_clk = (clks.HCLK_Frequency == clks.PCLK1_Frequency)
                     ? clks.PCLK1_Frequency
                     : (clks.PCLK1_Frequency * 2u);
    uint32_t psc = tim_clk / 1000000u;
    if (psc == 0u)    psc = 1u;
    if (psc > 65536u) psc = 65536u;

    tim_init.TIM_Period            = 99u;
    tim_init.TIM_Prescaler         = (uint16_t)(psc - 1u);
    tim_init.TIM_ClockDivision     = TIM_CKD_DIV1;
    tim_init.TIM_CounterMode       = TIM_CounterMode_Up;
    tim_init.TIM_RepetitionCounter = 0;
    TIM_TimeBaseInit(TIM4, &tim_init);

    //单脉冲：更新事件后自动清 CEN，不会连续触发
    TIM_SelectOnePulseMode(TIM4, TIM_OPMode_Single);

    //只有计数器真实溢出才算更新：软件写 UG 不产生多余的更新中断
    TIM_UpdateRequestConfig(TIM4, TIM_UpdateSource_Regular);

    TIM_ClearFlag(TIM4, TIM_FLAG_Update);
    TIM_ITConfig(TIM4, TIM_IT_Update, ENABLE);
    TIM4->CNT = 0u;
    TIM_Cmd(TIM4, DISABLE);

    //抢占优先级 0（与 USBHS_IRQn 复位默认抢占优先级 0 同级，禁止相互嵌套抢占）；
    //子优先级 1（低于 USBHS 子优先级 0），两者同时挂起时仍由 USBHS 优先响应
    nvic_init.NVIC_IRQChannel                   = TIM4_IRQn;
    nvic_init.NVIC_IRQChannelPreemptionPriority = 0;
    nvic_init.NVIC_IRQChannelSubPriority        = 1;
    nvic_init.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&nvic_init);
}

//主动停用 TIM4 并复位锁相状态（USB 挂起 / 拔线时调用，避免唤醒后 16 位时间戳回绕残留）
void usb_jit_reset(void)
{
    uint32_t mstatus = jit_irq_save();
    usb_jit_disarm_locked();
    jit_irq_restore(mstatus);
}

//--------------------------------------------------------------------+
// EP1 IN 完成：数字 PLL 更新相位并启动 TIM4 精确晚装填（8kHz~250Hz 通用）
//--------------------------------------------------------------------+

void usb_jit_on_ep1_in_complete(void)
{
    //当前配置槽位关闭 JIT（兼容模式）：确保 TIM4 处于停用态并立即返回，零 TIM4 中断
    if (!config_is_jit_enabled())
    {
        if (s_locked || s_pack_due || ((TIM4->CTLR1 & TIM_CEN) != 0u))
        {
            usb_jit_disarm_locked();
        }
        return;
    }

    uint32_t period_us = config_get_poll_interval_us();
    bool     is_hs     = (tud_speed_get() == TUSB_SPEED_HIGH);

    //USB 1.1 全速总线最小 HID 轮询周期为 1ms（1000us），避免高回报率配置在全速口反复失锁
    if (!is_hs && (period_us < 1000u))
    {
        period_us = 1000u;
    }

    if (period_us < USB_JIT_MIN_PERIOD_US)
    {
        period_us = USB_JIT_MIN_PERIOD_US;
    }
    else if (period_us > USB_JIT_MAX_PERIOD_US)
    {
        period_us = USB_JIT_MAX_PERIOD_US;
    }

    uint16_t period16 = (uint16_t)period_us;
    uint16_t now      = (uint16_t)TIM2->CNT;

    if (!s_locked || (period16 != s_locked_period_us))
    {
        //首次锁相、开启 JIT 或回报率切档：以本次 ACK 为相位原点并复位 8kHz 自适应窗口
        s_anchor_us        = now;
        s_locked_period_us = period16;
        s_relax_cnt        = 0u;
        s_8k_margin_us     = USB_JIT_8K_MARGIN_US;
        s_8k_win_frames    = 0u;
        s_8k_win_naks      = 0u;
        s_8k_clean_frames  = 0u;
        s_locked           = true;
    }
    else
    {
        //8kHz AIMD 自适应防 NAK 裕量（仅高速总线 8kHz 档生效，全速口跳过防误判）
        if ((period16 <= USB_JIT_MIN_PERIOD_US) && is_hs)
        {
            uint16_t dt = (uint16_t)(now - s_last_ack_us);
            if ((dt >= USB_JIT_8K_NAK_DT_MIN_US) && (dt <= USB_JIT_8K_NAK_DT_MAX_US))
            {
                //疑似单/多微帧 NAK（180~600us，覆盖连续 1~3 个微帧）
                s_8k_nak_total++;
                s_8k_clean_frames = 0u;
                if (++s_8k_win_naks >= USB_JIT_8K_NAK_THRESHOLD)
                {
                    s_8k_win_naks   = 0u;
                    s_8k_win_frames = 0u;
                    if (s_8k_margin_us < USB_JIT_8K_MAX_MARGIN_US)
                    {
                        uint16_t next_m = (uint16_t)(s_8k_margin_us + USB_JIT_8K_MARGIN_STEP_UP);
                        s_8k_margin_us = (next_m > USB_JIT_8K_MAX_MARGIN_US)
                                       ? USB_JIT_8K_MAX_MARGIN_US
                                       : next_m;
                    }
                }
            }
            else if (dt < USB_JIT_8K_NAK_DT_MIN_US)
            {
                //正常单微帧干净帧：仅此分支允许推进慢进收紧
                if (s_8k_margin_us > USB_JIT_8K_MARGIN_US)
                {
                    if (++s_8k_clean_frames >= USB_JIT_8K_CLEAN_FRAMES)
                    {
                        s_8k_clean_frames = 0u;
                        uint16_t next_m = (uint16_t)(s_8k_margin_us - USB_JIT_8K_MARGIN_STEP_DOWN);
                        s_8k_margin_us = (next_m < USB_JIT_8K_MARGIN_US)
                                       ? USB_JIT_8K_MARGIN_US
                                       : next_m;
                    }
                }
            }
            else
            {
                //异常超大间隔（dt > 600us，如主机短暂卡顿/恢复）：既不误记 NAK，也不推进收紧
                s_8k_clean_frames = 0u;
            }

            if (++s_8k_win_frames >= USB_JIT_8K_NAK_WIN_FRAMES)
            {
                s_8k_win_frames = 0u;
                s_8k_win_naks   = 0u;
            }
        }

        uint16_t expected = (uint16_t)(s_anchor_us + period16);
        int16_t  err      = (int16_t)(now - expected);

        int16_t max_err = (int16_t)(period16 >> 1);
        if (max_err > 60)
        {
            max_err = 60;
        }

        if ((err < -max_err) || (err > max_err))
        {
            //失锁（丢帧 / 主机挂起恢复 / 全速降级）：立即重新贴齐
            s_anchor_us = now;
            s_relax_cnt = 0u;
        }
        else if (err < 0)
        {
            //早到：立即贴齐最小相位，绝不因滞后错过下一帧 IN 令牌
            s_anchor_us = now;
            s_relax_cnt = 0u;
        }
        else
        {
            //准点或晚到：保持锁定在 expected 过滤单帧 xHCI 尖峰，
            //仅在 err >= 2us 持续晚到时缓慢放松 +1us 跟踪晶振 ppm 频差
            s_anchor_us = expected;
            if (err >= 2)
            {
                uint16_t relax_limit = (period16 <= 125u) ? 64u
                                     : ((period16 <= 500u) ? 8u : 1u);
                if (++s_relax_cnt >= relax_limit)
                {
                    s_relax_cnt = 0u;
                    s_anchor_us = (uint16_t)(s_anchor_us + 1u);
                }
            }
            else
            {
                s_relax_cnt = 0u;
            }
        }
    }

    uint16_t margin  = (period16 <= USB_JIT_MIN_PERIOD_US)
                     ? s_8k_margin_us
                     : (uint16_t)USB_JIT_LOW_MARGIN_US;
    uint16_t next_in = (uint16_t)(s_anchor_us + period16);
    int16_t  delay   = (int16_t)(next_in - now) - (int16_t)margin;

    s_last_ack_us = now;
    s_pack_due    = false;

    if (delay <= 2)
    {
        //本次 ACK 极度晚到，已越过理想装填点：立即放行主循环补帧，并清零干净帧计数防止反向收紧
        TIM_Cmd(TIM4, DISABLE);
        s_last_delay_us   = 0u;
        s_pack_due        = true;
        s_8k_clean_frames = 0u;
        s_jit_late_miss_count++;
    }
    else
    {
        s_last_delay_us = (uint16_t)delay;
        usb_jit_arm_tim4((uint16_t)delay);
    }
}

//--------------------------------------------------------------------+
// TIM4 更新中断：晚装填到期
//--------------------------------------------------------------------+

void TIM4_IRQHandler(void) __attribute__((interrupt("WCH-Interrupt-fast")));

void TIM4_IRQHandler(void)
{
    //直接读写寄存器保持叶子中断，配合 WCH-Interrupt-fast 零栈帧开销
    if ((TIM4->INTFR & TIM_IT_Update) != 0u)
    {
        TIM4->INTFR = (uint16_t)~TIM_IT_Update;
        //单脉冲模式下硬件溢出自动清 CEN；二次确认计数器处于停止态才置位，杜绝重装竞态
        if ((TIM4->CTLR1 & TIM_CEN) == 0u)
        {
            s_pack_due = true;
            s_jit_fire_count++;
        }
    }
}

//--------------------------------------------------------------------+
// 主循环接口
//--------------------------------------------------------------------+

//主循环原子门控与消费：JIT 关闭或未锁相时直通，锁相后仅在 TIM4 到期时原子清零并返回 true
bool usb_jit_try_consume_due(void)
{
    //兼容模式（JIT 关闭）：若刚从开启 JIT 的槽位盲切过来，立即停用 TIM4 并清状态
    if (!config_is_jit_enabled())
    {
        if (s_locked || s_pack_due || ((TIM4->CTLR1 & TIM_CEN) != 0u))
        {
            uint32_t mstatus = jit_irq_save();
            usb_jit_disarm_locked();
            jit_irq_restore(mstatus);
        }
        return true;
    }

    if (!s_locked)
    {
        return true;
    }

    if (s_pack_due)
    {
        uint32_t mstatus = jit_irq_save();
        if (s_pack_due)
        {
            s_pack_due = false;
            jit_irq_restore(mstatus);
            return true;
        }
        jit_irq_restore(mstatus);
        return false;
    }

    //退锁看门狗（短临界区保护，防止与 USBHS_IRQHandler 刚锁相并发冲突）
    if ((TIM4->CTLR1 & TIM_CEN) == 0u)
    {
        uint32_t mstatus = jit_irq_save();
        if (s_locked && !s_pack_due && ((TIM4->CTLR1 & TIM_CEN) == 0u) &&
            ((uint16_t)((uint16_t)TIM2->CNT - s_last_ack_us) >
             (uint16_t)(s_locked_period_us + USB_JIT_WATCHDOG_EXTRA_US)))
        {
            s_locked   = false;
            s_pack_due = false;
            jit_irq_restore(mstatus);
            return true;
        }
        jit_irq_restore(mstatus);
    }

    return false;
}

//--------------------------------------------------------------------+
// 诊断接口
//--------------------------------------------------------------------+

//原子读取 JIT 诊断快照
void usb_jit_get_diag(UsbJitDiag *out)
{
    if (out == 0)
    {
        return;
    }

    uint32_t mstatus = jit_irq_save();
    out->enabled       = config_is_jit_enabled() ? 1u : 0u;
    out->locked        = s_locked ? 1u : 0u;
    out->period_us     = s_locked ? s_locked_period_us : (uint16_t)config_get_poll_interval_us();
    out->margin_us     = s_8k_margin_us;
    out->last_delay_us = s_last_delay_us;
    out->fire_count    = s_jit_fire_count;
    out->miss_count    = s_jit_late_miss_count;
    out->nak_count     = s_8k_nak_total;
    jit_irq_restore(mstatus);
}
