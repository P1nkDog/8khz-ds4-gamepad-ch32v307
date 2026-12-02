/********************************** (C) COPYRIGHT *******************************
* File Name          : input_adc_dma.h
* Author             : P1nkDog
* Version            : V1.1.0
* Date               : 2026/12/01
* Description        : 摇杆双ADC规则同步 + 单次同步触发 + DMA1无中断搬运接口
*********************************************************************************/

#ifndef INPUT_ADC_DMA_H
#define INPUT_ADC_DMA_H

#include <stdint.h>

#include "input.h"

/*--------------------------------------------------------------------+
 * 模拟扳机预留槽位（Rank 3）
 *   0 = 只采 2 个 Rank（LX/LY + RX/RY），PB0/PB1 保持数字上拉输入；
 *   1 = 追加 Rank 3：ADC1 采 PB0/ADC_Channel_8（L2），ADC2 采 PB1/ADC_Channel_9（R2）。
 *
 *   打开此开关前须同步改造 input_read_buttons_at() 的 L2/R2 判定，
 *   当前硬件仍是数字扳机，故保持 0。
 *--------------------------------------------------------------------*/
#define INPUT_ADC_ENABLE_ANALOG_TRIGGERS 0

/*每个扫描周期的规则组长度：2（摇杆）或 3（摇杆 + 模拟扳机）*/
#define INPUT_ADC_RANK_COUNT (INPUT_ADC_ENABLE_ANALOG_TRIGGERS ? 3u : 2u)

/* 单次双 ADC 规则同步转换等待超时（微秒）
 *   ADCCLK = 12MHz、13.5 采样周期时，2-Rank 理论耗时 4.33us（3-Rank 约 6.5us）；
 *   50us 留约 10 倍余量，超时后回退上一次有效样本，绝不挂死主循环或输出全 0 极值。 */
#define INPUT_ADC_SYNC_WAIT_TIMEOUT_US 50u

/*初始化双ADC规则同步 + DMA1_Channel1（必须在 button_gpio_init() 之后调用，
  保证 PA5/PA6/PC4/PC5 最终落在 GPIO_Mode_AIN）*/
void input_adc_dma_init(void);

/*触发一次双 ADC 规则同步扫描（非阻塞）：
  HID 模式下在 gamepad_process() 入口最先调用，让 4.33us 的硬件转换与按键/逻辑处理并行。*/
void input_adc_dma_trigger(void);

/*等待本次扫描完成并读取 4 轴原始值（已加各 ADC 校准偏移并钳位到 0~4095）。
  若调用前未显式调过 input_adc_dma_trigger()（如 CDC 模式单独调 joystick_process），
  内部会自动触发一次转换再取数。*/
void input_adc_dma_read(JoystickData *data);

#if INPUT_ADC_ENABLE_ANALOG_TRIGGERS
/*读取 Rank 3 的扳机原始值（仅在 INPUT_ADC_ENABLE_ANALOG_TRIGGERS = 1 时可用）*/
void input_adc_dma_read_triggers(uint16_t *l2_raw, uint16_t *r2_raw);
#endif

#endif //INPUT_ADC_DMA_H
