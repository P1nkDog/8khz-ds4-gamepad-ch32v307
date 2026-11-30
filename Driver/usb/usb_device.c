/********************************** (C) COPYRIGHT  *******************************
* File Name          : usb_device.c
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/10/26
* Description        : USB设备栈初始化：角色=Device，速率=本芯片支持的最高速
*********************************************************************************/

#include "tusb.h"
#include "usb_device.h"
#include "usb_jit.h"

//--------------------------------------------------------------------+
// 静态配置
//--------------------------------------------------------------------+

static const tusb_rhport_init_t s_rh_init_device = {
    .role  = TUSB_ROLE_DEVICE,
    .speed = TUD_OPT_HIGH_SPEED ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL,
};

//--------------------------------------------------------------------+
// api接口
//--------------------------------------------------------------------+

//初始化USB设备栈
bool usb_device_init(void){
    //先初始化 TIM4 晚装填时基与状态，再启动 USBHS 中断，避免 ISR 早于 TIM4 就绪触发
    usb_jit_init();

    return tusb_init(BOARD_TUD_RHPORT, &s_rh_init_device);
}
