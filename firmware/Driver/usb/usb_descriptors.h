/********************************** (C) COPYRIGHT *******************************
* File Name          : usb_descriptors.h
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/07/29
* Description        : usb描述符路由层接口声明
********************************************************************************/

#ifndef USB_DESCRIPTORS_H
#define USB_DESCRIPTORS_H

#include <stdint.h>

//--------------------------------------------------------------------+
// USB 工作模式枚举
//--------------------------------------------------------------------+
typedef enum{
    USB_MODE_HID = 0,
    USB_MODE_CDC = 1,
} UsbMode;

//--------------------------------------------------------------------+
// 全局模式变量
//--------------------------------------------------------------------+
extern UsbMode current_mode;

//--------------------------------------------------------------------+
// api接口
//--------------------------------------------------------------------+
//初始化
void usb_desc_init(void);

//请求延迟软重启进入 CDC 配置模式（写入 BKP 一次性标志，不在 SET_REPORT 回调内直接复位）
void usb_request_reboot_to_cdc(void);

//主循环轮询延迟复位（常态仅 1 次 bool 判断，20ms 后写 BKP 魔术字并执行 NVIC_SystemReset）
void usb_check_pending_reboot(void);


#endif //USB_DESCRIPTORS_H
