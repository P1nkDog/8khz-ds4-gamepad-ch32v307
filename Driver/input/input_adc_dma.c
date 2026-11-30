/********************************** (C) COPYRIGHT *******************************
* File Name          : input_adc_dma.c
* Author             : P1nkDog
* Version            : V1.1.0
* Date               : 2026/12/01
* Description        : 摇杆双ADC规则同步 + 单次同步触发 + DMA1 Normal 无中断搬运
*
*   采样拓扑：ADC1（主）与 ADC2（从）规则同步（ADC_Mode_RegSimult）。
*     每帧入口软件触发一次扫描，硬件并行完成 2 个 Rank（4.33us @12MHz），
*     每对结果拼成 32 位字写进 ADC1->RDATAR（低 16 位 = ADC1，高 16 位 = ADC2），
*     DMA1_Channel1 Normal 单次搬运至 s_dma_buf[] 并置 TC1 标志。
*     转换期间 CPU 并行处理按键扫描、消抖与宏状态机，转换与逻辑处理完全重叠，
*     零异步拍频且零 DMA 中断抢占。
*
*   Rank 分配（v0.2.0 实测引脚）：
*     Rank 1：ADC1 = PC4/ADC_Channel_14（LX）  ↔ ADC2 = PA6/ADC_Channel_6 （RX）
*     Rank 2：ADC1 = PC5/ADC_Channel_15（LY）  ↔ ADC2 = PA5/ADC_Channel_5 （RY）
*     Rank 3：ADC1 = PB0/ADC_Channel_8 （L2）  ↔ ADC2 = PB1/ADC_Channel_9 （R2）← 预留
*********************************************************************************/

#include "input_adc_dma.h"

#include <stdbool.h>
#include "ch32v30x.h"
#include "us_timer.h"

//--------------------------------------------------------------------+
// 参数
//--------------------------------------------------------------------+

//采样时间：13.5 个 ADCCLK。ADCCLK = PCLK2/6 = 12MHz 时单通道
//  (13.5 + 12.5) / 12MHz = 2.167us；双 ADC 并行，2 个 Rank 一轮 4.33us。
#define INPUT_ADC_SAMPLE_TIME       ADC_SampleTime_13Cycles5

//上电预置值：摇杆轴填中点，扳机轴填"松开"（0）
#define INPUT_ADC_AXIS_NEUTRAL      2048u
#define INPUT_ADC_TRIGGER_RELEASED  0u

//--------------------------------------------------------------------+
// 状态
//--------------------------------------------------------------------+

//DMA 落地缓冲（Normal 单次模式）：每字低 16 位 = ADC1，高 16 位 = ADC2
static volatile uint32_t s_dma_buf[INPUT_ADC_RANK_COUNT];

//最近一次成功完成（TC1 置位）的有效样本缓存：超时兜底用，避免异常超时返回全 0 极值
static uint32_t s_last_valid_buf[INPUT_ADC_RANK_COUNT];

//是否有一次已触发、尚未读取的转换正在进行
static bool s_conv_pending;

//两个 ADC 各自的校准偏移（Get_CalibrationValue() 的返回值）
static int16_t s_cal_offset_adc1;
static int16_t s_cal_offset_adc2;

//--------------------------------------------------------------------+
// 内部函数
//--------------------------------------------------------------------+

//把 4 个（或 6 个）模拟引脚切到 AIN
static void input_adc_dma_pins_init(void)
{
    GPIO_InitTypeDef gpio_init = {0};

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA | RCC_APB2Periph_GPIOC, ENABLE);

    //PA6/PA5 = 右摇杆 X/Y（ADC_Channel_6 / ADC_Channel_5）
    gpio_init.GPIO_Pin  = GPIO_Pin_5 | GPIO_Pin_6;
    gpio_init.GPIO_Mode = GPIO_Mode_AIN;
    GPIO_Init(GPIOA, &gpio_init);

    //PC4/PC5 = 左摇杆 X/Y（ADC_Channel_14 / ADC_Channel_15）
    gpio_init.GPIO_Pin  = GPIO_Pin_4 | GPIO_Pin_5;
    gpio_init.GPIO_Mode = GPIO_Mode_AIN;
    GPIO_Init(GPIOC, &gpio_init);

#if INPUT_ADC_ENABLE_ANALOG_TRIGGERS
    //PB0/PB1 = L2/R2（ADC_Channel_8 / ADC_Channel_9），仅模拟扳机版本启用
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);
    gpio_init.GPIO_Pin  = GPIO_Pin_0 | GPIO_Pin_1;
    gpio_init.GPIO_Mode = GPIO_Mode_AIN;
    GPIO_Init(GPIOB, &gpio_init);
#endif
}

//统一的 ADC 参数写入（校准阶段与同步阶段各调一次）
static void input_adc_dma_apply_config(ADC_TypeDef *adc, uint32_t mode,
                                       uint32_t trigger, uint8_t scan,
                                       uint8_t channel_count)
{
    ADC_InitTypeDef adc_init = {0};

    adc_init.ADC_Mode               = mode;
    adc_init.ADC_ScanConvMode       = scan;
    adc_init.ADC_ContinuousConvMode = DISABLE;
    adc_init.ADC_ExternalTrigConv   = trigger;
    adc_init.ADC_DataAlign          = ADC_DataAlign_Right;
    adc_init.ADC_NbrOfChannel       = channel_count;
    adc_init.ADC_OutputBuffer       = ADC_OutputBuffer_Disable;
    adc_init.ADC_Pga                = ADC_Pga_1;
    ADC_Init(adc, &adc_init);
}

//DMA1_Channel1：32 位、单次 Normal 模式、无中断（每次触发前复位计数，杜绝错位串道）
static void input_adc_dma_dma_init(void)
{
    DMA_InitTypeDef dma_init = {0};

    RCC_AHBPeriphClockCmd(RCC_AHBPeriph_DMA1, ENABLE);
    DMA_Cmd(DMA1_Channel1, DISABLE);
    DMA_DeInit(DMA1_Channel1);
    DMA_ClearFlag(DMA1_FLAG_GL1 | DMA1_FLAG_HT1 | DMA1_FLAG_TC1 | DMA1_FLAG_TE1);

    dma_init.DMA_PeripheralBaseAddr = (uint32_t)&ADC1->RDATAR;
    dma_init.DMA_MemoryBaseAddr     = (uint32_t)&s_dma_buf[0];
    dma_init.DMA_DIR                = DMA_DIR_PeripheralSRC;
    dma_init.DMA_BufferSize         = INPUT_ADC_RANK_COUNT;
    dma_init.DMA_PeripheralInc      = DMA_PeripheralInc_Disable;
    dma_init.DMA_MemoryInc          = DMA_MemoryInc_Enable;
    dma_init.DMA_PeripheralDataSize = DMA_PeripheralDataSize_Word;
    dma_init.DMA_MemoryDataSize     = DMA_MemoryDataSize_Word;
    dma_init.DMA_Mode               = DMA_Mode_Normal;
    dma_init.DMA_Priority           = DMA_Priority_VeryHigh;
    dma_init.DMA_M2M                = DMA_M2M_Disable;
    DMA_Init(DMA1_Channel1, &dma_init);
}

//等待正在进行的单次扫描完成（带超时兜底）；成功收到 TC1 时刷新 s_last_valid_buf[]
static void input_adc_dma_wait_done(void)
{
    uint32_t start;
    bool completed = false;

    if (!s_conv_pending)
    {
        return;
    }

    start = micros();
    while (DMA_GetFlagStatus(DMA1_FLAG_TC1) == RESET)
    {
        if ((uint32_t)(micros() - start) >= INPUT_ADC_SYNC_WAIT_TIMEOUT_US)
        {
            break;
        }
    }

    completed = (DMA_GetFlagStatus(DMA1_FLAG_TC1) != RESET);
    s_conv_pending = false;

    if (completed)
    {
        __asm volatile("" ::: "memory");
        for (uint8_t rank = 0u; rank < INPUT_ADC_RANK_COUNT; rank++)
        {
            s_last_valid_buf[rank] = s_dma_buf[rank];
        }
    }
}

//校准偏移：raw + offset 后钳位到 12-bit 量程
static uint16_t input_adc_dma_apply_offset(uint16_t raw, int16_t offset)
{
    int32_t adjusted = (int32_t)raw + (int32_t)offset;

    if (adjusted < 0)
    {
        adjusted = 0;
    }
    else if (adjusted > 4095)
    {
        adjusted = 4095;
    }

    return (uint16_t)adjusted;
}

//--------------------------------------------------------------------+
// 公共接口
//--------------------------------------------------------------------+

//初始化双 ADC 规则同步 + DMA1_Channel1
void input_adc_dma_init(void)
{
    uint8_t rank;

    //0) 缓冲预置：避免未触发前读取拿到全 0（看起来像摇杆推到极限）
    for (rank = 0u; rank < INPUT_ADC_RANK_COUNT; rank++)
    {
        uint16_t initial = (rank < 2u) ? INPUT_ADC_AXIS_NEUTRAL
                                       : INPUT_ADC_TRIGGER_RELEASED;
        uint32_t packed = ((uint32_t)initial << 16) | initial;
        s_dma_buf[rank]        = packed;
        s_last_valid_buf[rank] = packed;
    }
    s_conv_pending    = false;
    s_cal_offset_adc1 = 0;
    s_cal_offset_adc2 = 0;

    //1) 时钟：ADC 时钟 = PCLK2/6 = 72MHz/6 = 12MHz（手册 fADC <= 14MHz）
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_ADC1 | RCC_APB2Periph_ADC2, ENABLE);
    RCC_ADCCLKConfig(RCC_PCLK2_Div6);

    input_adc_dma_pins_init();

    //2) 独立模式 + 单通道 + 无外部触发，先各自校准
    ADC_DeInit(ADC1);
    ADC_DeInit(ADC2);
    input_adc_dma_apply_config(ADC1, ADC_Mode_Independent, ADC_ExternalTrigConv_None,
                               DISABLE, 1);
    input_adc_dma_apply_config(ADC2, ADC_Mode_Independent, ADC_ExternalTrigConv_None,
                               DISABLE, 1);

    ADC_DMACmd(ADC1, DISABLE);
    ADC_DMACmd(ADC2, DISABLE);
    ADC_ExternalTrigConvCmd(ADC1, DISABLE);
    ADC_ExternalTrigConvCmd(ADC2, DISABLE);

    ADC_Cmd(ADC1, ENABLE);
    ADC_Cmd(ADC2, ENABLE);
    ADC_BufferCmd(ADC1, DISABLE);
    ADC_BufferCmd(ADC2, DISABLE);

    s_cal_offset_adc1 = Get_CalibrationValue(ADC1);
    s_cal_offset_adc2 = Get_CalibrationValue(ADC2);

    //3) 先关 ADON 再切换规则同步模式与通道序列，配完后重新使能 ADC1/ADC2
    ADC_Cmd(ADC1, DISABLE);
    ADC_Cmd(ADC2, DISABLE);

    input_adc_dma_apply_config(ADC1, ADC_Mode_RegSimult, ADC_ExternalTrigConv_None,
                               ENABLE, (uint8_t)INPUT_ADC_RANK_COUNT);
    input_adc_dma_apply_config(ADC2, ADC_Mode_RegSimult, ADC_ExternalTrigConv_None,
                               ENABLE, (uint8_t)INPUT_ADC_RANK_COUNT);

    ADC_RegularChannelConfig(ADC1, ADC_Channel_14, 1, INPUT_ADC_SAMPLE_TIME);  // LX (PC4)
    ADC_RegularChannelConfig(ADC1, ADC_Channel_15, 2, INPUT_ADC_SAMPLE_TIME);  // LY (PC5)
    ADC_RegularChannelConfig(ADC2, ADC_Channel_6,  1, INPUT_ADC_SAMPLE_TIME);  // RX (PA6)
    ADC_RegularChannelConfig(ADC2, ADC_Channel_5,  2, INPUT_ADC_SAMPLE_TIME);  // RY (PA5)
#if INPUT_ADC_ENABLE_ANALOG_TRIGGERS
    ADC_RegularChannelConfig(ADC1, ADC_Channel_8,  3, INPUT_ADC_SAMPLE_TIME);  // L2
    ADC_RegularChannelConfig(ADC2, ADC_Channel_9,  3, INPUT_ADC_SAMPLE_TIME);  // R2
#endif

    //4) 清空校准阶段可能残留的 EOC/RDATAR，DMA 请求保持关闭，由 trigger() 重装后再打开
    (void)ADC1->RDATAR;
    (void)ADC2->RDATAR;
    ADC1->STATR = 0u;
    ADC2->STATR = 0u;

    ADC_DMACmd(ADC2, DISABLE);
    ADC_DMACmd(ADC1, DISABLE);

    //   主从触发：ADC1 由软件 SWSTART 启动；ADC2 在同步模式下由 ADC1 启动沿带动
    ADC_ExternalTrigConvCmd(ADC1, ENABLE);
    ADC_ExternalTrigConvCmd(ADC2, ENABLE);

    ADC_Cmd(ADC1, ENABLE);
    ADC_Cmd(ADC2, ENABLE);

    //5) 初始化 DMA1_Channel1（Normal 模式，每次 trigger 时重装计数并使能）
    input_adc_dma_dma_init();
}

//触发一次双 ADC 规则同步扫描（非阻塞）
void input_adc_dma_trigger(void)
{
    //防御性保护：若上一轮尚未收尾，先等其完成
    if (s_conv_pending)
    {
        input_adc_dma_wait_done();
    }

    //先关 ADC1 DMA 请求并读空 RDATAR / 清 STATR，再重装并使能 DMA1_Channel1，
    //彻底清除上一帧可能残留的 ADC→DMA 握手请求，防止 Rank1/Rank2 错位与 1 帧滞后。
    ADC_DMACmd(ADC1, DISABLE);
    (void)ADC1->RDATAR;
    (void)ADC2->RDATAR;
    ADC1->STATR = 0u;
    ADC2->STATR = 0u;

    //触发前清零落地缓冲（超时兜底由 s_last_valid_buf 承担，不会把 0 暴露给调用方）
    for (uint8_t rank = 0u; rank < INPUT_ADC_RANK_COUNT; rank++)
    {
        s_dma_buf[rank] = 0u;
    }

    DMA_Cmd(DMA1_Channel1, DISABLE);
    DMA_ClearFlag(DMA1_FLAG_GL1);
    DMA_SetCurrDataCounter(DMA1_Channel1, INPUT_ADC_RANK_COUNT);
    DMA_Cmd(DMA1_Channel1, ENABLE);

    ADC_DMACmd(ADC1, ENABLE);
    s_conv_pending = true;
    ADC_SoftwareStartConvCmd(ADC1, ENABLE);
}

//等待扫描完成并解包 4 轴原始值（超时自动回退上次有效样本）
void input_adc_dma_read(JoystickData *data)
{
    uint32_t word_rank1;
    uint32_t word_rank2;

    if (data == 0)
    {
        return;
    }

    //未预先触发（例如 CDC 模式单独调用 joystick_process()）：自动按需触发一次
    if (!s_conv_pending)
    {
        input_adc_dma_trigger();
    }

    input_adc_dma_wait_done();

    word_rank1 = s_last_valid_buf[0];
    word_rank2 = s_last_valid_buf[1];

    //低 16 位 = ADC1（左），高 16 位 = ADC2（右）
    data->lx = input_adc_dma_apply_offset((uint16_t)(word_rank1 & 0xFFFFu), s_cal_offset_adc1);
    data->ly = input_adc_dma_apply_offset((uint16_t)(word_rank2 & 0xFFFFu), s_cal_offset_adc1);
    data->rx = input_adc_dma_apply_offset((uint16_t)(word_rank1 >> 16),       s_cal_offset_adc2);
    data->ry = input_adc_dma_apply_offset((uint16_t)(word_rank2 >> 16),       s_cal_offset_adc2);
}

#if INPUT_ADC_ENABLE_ANALOG_TRIGGERS
//读取 Rank 3 模拟扳机原始值（超时自动回退上次有效样本）
void input_adc_dma_read_triggers(uint16_t *l2_raw, uint16_t *r2_raw)
{
    uint32_t word_rank3;

    if ((l2_raw == 0) || (r2_raw == 0))
    {
        return;
    }

    if (s_conv_pending)
    {
        input_adc_dma_wait_done();
    }

    word_rank3 = s_last_valid_buf[2];

    *l2_raw = input_adc_dma_apply_offset((uint16_t)(word_rank3 & 0xFFFFu), s_cal_offset_adc1);
    *r2_raw = input_adc_dma_apply_offset((uint16_t)(word_rank3 >> 16),       s_cal_offset_adc2);
}
#endif
