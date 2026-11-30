/********************************** (C) COPYRIGHT  *******************************
* File Name          : input.h
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/07/09
* Description        : 手柄GPIO按键和摇杆ADC读取接口定义
*********************************************************************************/

#ifndef INPUT_H
#define INPUT_H

#include <stdint.h>

//--------------------------------------------------------------------+
// 数据结构
//--------------------------------------------------------------------+

// 摇杆数据
typedef struct{
    uint16_t lx;
    uint16_t ly;
    uint16_t rx;
    uint16_t ry;
} JoystickData;






//--------------------------------------------------------------------+
// GPIO按键定义
//--------------------------------------------------------------------+
// 方向键
#define INPUT_MASK_UP        (1U <<  0)   // PE9  网络UP
#define INPUT_MASK_RIGHT     (1U <<  1)   // PE8  网络RIGHT
#define INPUT_MASK_DOWN      (1U <<  2)   // PE11 网络DOWN
#define INPUT_MASK_LEFT      (1U <<  3)   // PE10 网络LEFT
// 面键（网表命名 A/B/X/Y）
#define INPUT_MASK_BTN_X     (1U <<  4)   // PB11 网络X
#define INPUT_MASK_BTN_A     (1U <<  5)   // PE13 网络A
#define INPUT_MASK_BTN_B     (1U <<  6)   // PE14 网络B
#define INPUT_MASK_BTN_Y     (1U <<  7)   // PE15 网络Y
// 肩键
#define INPUT_MASK_L1        (1U <<  8)   // PE7  网络L1（高电平有效）
#define INPUT_MASK_R1        (1U <<  9)   // PB10 网络R1（高电平有效）
#define INPUT_MASK_L2        (1U << 10)   // PB0  网络L2
#define INPUT_MASK_R2        (1U << 11)   // PB1  网络R2
// 摇杆按下
#define INPUT_MASK_L3        (1U << 12)   // PA7  JS2按键（左摇杆）低电平有效
#define INPUT_MASK_R3        (1U << 13)   // PE1  JS1按键（右摇杆）低电平有效
// 系统键
#define INPUT_MASK_PS        (1U << 14)   // PE12 网络PS
#define INPUT_MASK_SELECT    (1U << 15)   // PB12 SW2
#define INPUT_MASK_START     (1U << 16)   // PB14 SW4
#define INPUT_MASK_TOUCHPAD  (1U << 17)   // PB13 SW3
// 扩展按键 BTN1~BTN8
//   v0.2.0 主板上部分脚位未引出；出厂默认映射表 buttonMapDefault 中为禁用（mask=0），
//   但均参与 26 路按键动态重映射（组 4）与宏触发（组 5~12），可在上位机按需启用。
#define INPUT_MASK_BTN1      (1U << 18)   // PD1
#define INPUT_MASK_BTN2      (1U << 19)   // PD2
#define INPUT_MASK_BTN3      (1U << 20)   // PD3
#define INPUT_MASK_BTN4      (1U << 21)   // PD4
#define INPUT_MASK_BTN5      (1U << 22)   // PD5
#define INPUT_MASK_BTN6      (1U << 23)   // PD6
#define INPUT_MASK_BTN7      (1U << 24)   // PD7
#define INPUT_MASK_BTN8      (1U << 25)   // PB3（JTAG 已释放，SWD 保留）


//--------------------------------------------------------------------+
// 接口定义
//--------------------------------------------------------------------+

//初始化输入硬件（GPIO，ADC）
void input_init(void);
//触发一次双 ADC 摇杆同步采样（非阻塞，配合 input_read_joystick 实现与按键处理并行）
void input_trigger_joystick(void);
//读取摇杆
void input_read_joystick(JoystickData *data);
//读取GPIO按键（兼容接口，内部调用 micros()）
void input_read_buttons(uint32_t *buttons);
//读取GPIO按键（热路径接口：由调用方传入本帧共享 micros()，避免重复关中断）
void input_read_buttons_at(uint32_t *buttons, uint32_t now_us);


#endif //INPUT_H