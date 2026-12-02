/********************************** (C) COPYRIGHT  *******************************
* File Name          : input.c
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/07/09
* Description        : 手柄GPIO按键和摇杆ADC读取
*********************************************************************************/

#include "input.h"
#include "ch32v30x.h"
#include "config.h"
#include "us_timer.h"
#include "input_adc_dma.h"
#include "lat_probe.h"

//--------------------------------------------------------------------+
// 按键消抖状态（26 键独立 1A 双边沿急切锁定窗）
//  每键采用对称急切消抖（Symmetric Eager Debounce）：
//  未锁定状态下，按下或松开边沿在第 1 帧立即翻转 btn_stable 并开启
//  debounce_ms 锁定窗屏蔽触点回弹；窗口到期后同帧同步真实电平，
//  消除机械开关按下/松开硬延迟且避免极短点按粘连。
//
//  时间比较一律用 uint32_t 无符号减法 (now - lock_us)：micros() 的 32-bit
//  计数器约 71.5 分钟回绕一次，无符号减法在回绕点依然给出正确的"经过时长"。
//--------------------------------------------------------------------+
#define INPUT_DEBOUNCE_KEY_COUNT 26U   // Bit0~17 标准键 + Bit18~25 扩展键

static uint32_t btn_stable;                                 // 已通过消抖的稳定位图
static uint32_t btn_locked;                                 // 每键锁定窗激活位图（bit i = 1 表示锁定中）
static uint32_t btn_lock_us[INPUT_DEBOUNCE_KEY_COUNT];      // 每键进入锁定窗的 micros() 起始时刻

//--------------------------------------------------------------------+
// ADC（已迁移到双 ADC + DMA 单次同步触发模块 input_adc_dma.c）
//--------------------------------------------------------------------+

//--------------------------------------------------------------------+
// GPIO初始化
//--------------------------------------------------------------------+
static void button_gpio_init(void){
    GPIO_InitTypeDef GPIO_InitStructure={0};

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_AFIO, ENABLE);     //写 AFIO->PCFR1 前必须先开 AFIO 时钟
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA, ENABLE);
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOD, ENABLE);
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOE, ENABLE);

    // 关闭 JTAG-DP、保留 SW-DP：AFIO_PCFR1.SWJ_CFG[2:0] = 010
    // 释放 PB3(JTDO)/PB4(NJTRST)/PA15(JTDI) 作普通 GPIO，
    // PA13(SWDIO)/PA14(SWCLK) 仍是调试口，不会被一起关掉。
    // 标准库只提供 GPIO_Remap_SWJ_Disable（JTAG+SWD 全关），所以这里直接写寄存器。
    AFIO->PCFR1 = (AFIO->PCFR1 & ~AFIO_PCFR1_SWJ_CFG) | AFIO_PCFR1_SWJ_CFG_JTAGDISABLE;

    // ---- 低电平有效按键：内部上拉 ----
    // PE1,PE8~PE15（PE0 未使用，PE7 是 L1 高有效，都不在此掩码里）
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_1 |
                                  GPIO_Pin_8 | GPIO_Pin_9 | GPIO_Pin_10 |
                                  GPIO_Pin_11 | GPIO_Pin_12 | GPIO_Pin_13 | GPIO_Pin_14 |
                                  GPIO_Pin_15;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOE, &GPIO_InitStructure);

    // PB0,PB1,PB3,PB11,PB12,PB13,PB14（PB4 未使用，PB10 是 R1 高有效，都不在此掩码里）
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_0 | GPIO_Pin_1 | GPIO_Pin_3 |
                                  GPIO_Pin_11 | GPIO_Pin_12 | GPIO_Pin_13 | GPIO_Pin_14;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOB, &GPIO_InitStructure);

    // PD1~PD7：BTN1~BTN7
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_1 | GPIO_Pin_2 | GPIO_Pin_3 | GPIO_Pin_4 |
                                  GPIO_Pin_5 | GPIO_Pin_6 | GPIO_Pin_7;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOD, &GPIO_InitStructure);

    // PA7：左摇杆按下（L3，JS2按键）
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_7;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOA, &GPIO_InitStructure);

    // ---- 高电平有效按键：内部下拉 ----
    // PE7 = L1，板上无外部下拉电阻，靠内部下拉保证松开时为低电平
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_7;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPD;
    GPIO_Init(GPIOE, &GPIO_InitStructure);

    // PB10 = R1，同上
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_10;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPD;
    GPIO_Init(GPIOB, &GPIO_InitStructure);
}

//--------------------------------------------------------------------+
// 公共接口
//--------------------------------------------------------------------+

//初始化输入硬件（GPIO，ADC）
void input_init(void){
    //先配数字按键，再配模拟引脚：保证 PA5/PA6/PC4/PC5 最终落在 GPIO_Mode_AIN
    button_gpio_init();
    input_adc_dma_init();

    //消抖状态清零：基准态从"全松开、全未锁定"开始，避免上电瞬间残留脏时间戳
    btn_stable = 0u;
    btn_locked = 0u;
    for (uint8_t i = 0; i < INPUT_DEBOUNCE_KEY_COUNT; i++) {
        btn_lock_us[i] = 0u;
    }
}

//触发一次摇杆同步采样（非阻塞）
void input_trigger_joystick(void){
    input_adc_dma_trigger();
}

//读取摇杆
void input_read_joystick(JoystickData *data){
    input_adc_dma_read(data);
}

//读取标准按键（热路径：4 端口 INDR 一次性快照 + 稀疏位消抖 + 复用外部 now_us）
void input_read_buttons_at(uint32_t *buttons, uint32_t now_us){

    // 4 次端口寄存器直读替代 26 次库函数调用：大幅压低耗时且同端口按键严格同步
    const uint32_t pa = GPIOA->INDR;
    const uint32_t pb = GPIOB->INDR;
    const uint32_t pd = GPIOD->INDR;
    const uint32_t pe = GPIOE->INDR;
    uint32_t raw = 0u;

    // 方向键（低有效）
    if ((pe & GPIO_Pin_9)  == 0u) raw |= INPUT_MASK_UP;
    if ((pe & GPIO_Pin_8)  == 0u) raw |= INPUT_MASK_RIGHT;
    if ((pe & GPIO_Pin_11) == 0u) raw |= INPUT_MASK_DOWN;
    if ((pe & GPIO_Pin_10) == 0u) raw |= INPUT_MASK_LEFT;

    // 面键 A/B/X/Y（低有效）
    if ((pe & GPIO_Pin_13) == 0u) raw |= INPUT_MASK_BTN_A;
    if ((pe & GPIO_Pin_14) == 0u) raw |= INPUT_MASK_BTN_B;
    if ((pe & GPIO_Pin_15) == 0u) raw |= INPUT_MASK_BTN_Y;
    if ((pb & GPIO_Pin_11) == 0u) raw |= INPUT_MASK_BTN_X;

    // 肩键：L1/R1 高电平有效（内部下拉），L2/R2 低电平有效（内部上拉）
    if ((pe & GPIO_Pin_7)  != 0u) raw |= INPUT_MASK_L1;
    if ((pb & GPIO_Pin_10) != 0u) raw |= INPUT_MASK_R1;
    if ((pb & GPIO_Pin_0)  == 0u) raw |= INPUT_MASK_L2;
    if ((pb & GPIO_Pin_1)  == 0u) raw |= INPUT_MASK_R2;

    // 摇杆按下 L3/R3（低有效）
    if ((pa & GPIO_Pin_7)  == 0u) raw |= INPUT_MASK_L3;
    if ((pe & GPIO_Pin_1)  == 0u) raw |= INPUT_MASK_R3;

    // PS / Select / Start / Touchpad（低有效）
    if ((pe & GPIO_Pin_12) == 0u) raw |= INPUT_MASK_PS;
    if ((pb & GPIO_Pin_12) == 0u) raw |= INPUT_MASK_SELECT;   // SW2
    if ((pb & GPIO_Pin_14) == 0u) raw |= INPUT_MASK_START;    // SW4
    if ((pb & GPIO_Pin_13) == 0u) raw |= INPUT_MASK_TOUCHPAD; // SW3

    // 扩展按键 BTN1~BTN8（出厂默认禁用，支持通过组 4 动态重映射或组 5~12 宏触发）
    if ((pd & GPIO_Pin_1)  == 0u) raw |= INPUT_MASK_BTN1;
    if ((pd & GPIO_Pin_2)  == 0u) raw |= INPUT_MASK_BTN2;
    if ((pd & GPIO_Pin_3)  == 0u) raw |= INPUT_MASK_BTN3;
    if ((pd & GPIO_Pin_4)  == 0u) raw |= INPUT_MASK_BTN4;
#if !LAT_PROBE_ENABLE
    if ((pd & GPIO_Pin_5)  == 0u) raw |= INPUT_MASK_BTN5;
    if ((pd & GPIO_Pin_6)  == 0u) raw |= INPUT_MASK_BTN6;
    if ((pd & GPIO_Pin_7)  == 0u) raw |= INPUT_MASK_BTN7;
    if ((pb & GPIO_Pin_3)  == 0u) raw |= INPUT_MASK_BTN8;
#endif

    // 26 键独立 1A 双边沿急切锁定窗消抖（O(1) 读全局设置；稳态无变化且无锁定时零循环跳过）
    uint8_t debounce_ms = g_gamepadSettings.debounce_ms;
    if (debounce_ms > CONFIG_DEBOUNCE_MAX_MS) {
        debounce_ms = CONFIG_DEBOUNCE_MAX_MS;
    }

    if (debounce_ms == 0U) {
        btn_stable = raw;
        btn_locked = 0u;
        *buttons   = btn_stable;
        return;
    }

    const uint32_t debounce_us = (uint32_t)debounce_ms * 1000U;

    // 阶段 1：解除已到期的防回弹锁定窗
    if (btn_locked != 0u) {
        uint32_t locked = btn_locked;
        while (locked != 0u) {
            const uint8_t  i    = (uint8_t)__builtin_ctz(locked);
            const uint32_t mask = (1UL << i);
            locked &= ~mask;

            if ((uint32_t)(now_us - btn_lock_us[i]) >= debounce_us) {
                btn_locked &= ~mask;
            }
        }
    }

    // 阶段 2：急切响应所有未锁定键的边沿变化（按下/松开均第 1 帧立即生效并开启锁定窗）
    uint32_t changed = (raw ^ btn_stable) & ~btn_locked;
    while (changed != 0u) {
        const uint8_t  i    = (uint8_t)__builtin_ctz(changed);
        const uint32_t mask = (1UL << i);
        changed &= ~mask;

        btn_stable    ^= mask;
        btn_locked    |= mask;
        btn_lock_us[i] = now_us;
    }

    *buttons = btn_stable;
}

//读取标准按键（兼容接口）
void input_read_buttons(uint32_t *buttons){
    input_read_buttons_at(buttons, micros());
}