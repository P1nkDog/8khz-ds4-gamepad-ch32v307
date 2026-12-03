/********************************** (C) COPYRIGHT  *******************************
* File Name          : usb_descriptors.c
* Author             : P1nkDog
* Version            : V1.0.0
* Date               : 2026/07/29
* Description        : USB描述符路由层，根据模式返回HID或CDC描述符
*********************************************************************************/

#include <stdbool.h>
#include <string.h>
#include "tusb.h"
#include "debug.h"
#include "usb_descriptors.h"
#include "ds4_descriptors.h"
#include "cdc_descriptors.h"
#include "config.h"
#include "us_timer.h"
#include "ch32v30x.h"

//--------------------------------------------------------------------+
// BKP 一次性软切 CDC 魔术字与延迟复位状态
//--------------------------------------------------------------------+
#define USB_BOOT_CDC_MAGIC_1     0x5A5Au
#define USB_BOOT_CDC_MAGIC_2     0xCDC0u
#define USB_CDC_REBOOT_DELAY_US  20000u   // 20ms：确保 EP0 控制传输状态阶段完整结束

static bool     s_cdc_reboot_pending = false;
static uint32_t s_cdc_reboot_req_us  = 0u;

static void usb_bkp_enable_access(void) {
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_PWR | RCC_APB1Periph_BKP, ENABLE);
    PWR->CTLR |= PWR_CTLR_DBP;
}

void usb_request_reboot_to_cdc(void) {
    if (!s_cdc_reboot_pending) {
        s_cdc_reboot_pending = true;
        s_cdc_reboot_req_us  = micros();
    }
}

void usb_check_pending_reboot(void) {
    if (!s_cdc_reboot_pending) return;
    if ((uint32_t)(micros() - s_cdc_reboot_req_us) < USB_CDC_REBOOT_DELAY_US) return;

    usb_bkp_enable_access();
    BKP->DATAR1 = USB_BOOT_CDC_MAGIC_1;
    BKP->DATAR2 = USB_BOOT_CDC_MAGIC_2;
    NVIC_SystemReset();
}

//--------------------------------------------------------------------+
// 全局模式变量
//--------------------------------------------------------------------+
UsbMode current_mode = USB_MODE_HID;

//--------------------------------------------------------------------+
// 可变的配置描述符副本（bInterval 需按配置的回报率改写）
//--------------------------------------------------------------------+
static uint8_t s_hid_cfg_desc[PS4_CONFIG1_DESC_SIZE];

//--------------------------------------------------------------------+
// 初始化：读取 PB12（Select / SW2）按键，决定工作模式
//--------------------------------------------------------------------+
void usb_desc_init(void) {
    GPIO_InitTypeDef GPIO_InitStructure = {0};

    // 使能 GPIOB 时钟
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);

    // 配置 PB12 为上拉输入
    GPIO_InitStructure.GPIO_Pin  = GPIO_Pin_12;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOB, &GPIO_InitStructure);

    // 等待上拉电阻将引脚拉高（烧录后引脚浮空，需要时间稳定）
    Delay_Ms(10);

    // 检查 BKP 一次性软切 CDC 标志：命中则立即清零，确保下次重启自动回 HID
    usb_bkp_enable_access();
    bool bkp_cdc = (BKP->DATAR1 == USB_BOOT_CDC_MAGIC_1) &&
                   (BKP->DATAR2 == USB_BOOT_CDC_MAGIC_2);
    if (bkp_cdc) {
        BKP->DATAR1 = 0u;
        BKP->DATAR2 = 0u;
    }

    // 读取按键状态：低电平 = 按下 = CDC 模式；或命中 BKP 一次性软切标志
    if ((GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_12) == Bit_RESET) || bkp_cdc) {
        current_mode = USB_MODE_CDC;
    } else {
        current_mode = USB_MODE_HID;
    }

    // 回报率由描述符 bInterval 决定
    //   高速口上 bInterval 的单位是 125us，实际周期 = 2^(bInterval-1) x 125us，
    //   所以 6 档档位正好对应 6-level：250Hz→6(4ms) … 8kHz→1(125us)。
    memcpy(s_hid_cfg_desc, ps4_configuration_descriptor, PS4_CONFIG1_DESC_SIZE);

    // config_get() 在配置组未注册时返回 NULL，这里兜底到默认档，避免解引用空指针
    const PollingRateConfig *poll_cfg =
        (const PollingRateConfig *)config_get(CONFIG_ID_POLLING_RATE);
    uint32_t level = (poll_cfg != NULL) ? (uint32_t)poll_cfg->level : (uint32_t)POLL_RATE_1000;

    if (level > (uint32_t)POLL_RATE_8000) level = (uint32_t)POLL_RATE_1000;  // 越界回退默认档
    uint8_t binterval = (uint8_t)(6u - level);               // 250Hz→6 … 8kHz→1
    s_hid_cfg_desc[PS4_CFG_DESC_BINTERVAL_IN]  = binterval;
    s_hid_cfg_desc[PS4_CFG_DESC_BINTERVAL_OUT] = binterval;
}

//--------------------------------------------------------------------+
// TinyUSB Device Descriptor 回调（路由）
//--------------------------------------------------------------------+
uint8_t const *tud_descriptor_device_cb(void) {
    if (current_mode == USB_MODE_HID) {
        return ps4_device_descriptor;
    } else {
        return (uint8_t const *)&cdc_device_descriptor;
    }
}

//--------------------------------------------------------------------+
// TinyUSB Configuration Descriptor 回调（路由）
//--------------------------------------------------------------------+
uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    if (current_mode == USB_MODE_HID) {
        return s_hid_cfg_desc;
    } else {
        return cdc_configuration_descriptor;
    }
}

//--------------------------------------------------------------------+
// TinyUSB Device Qualifier 回调
//--------------------------------------------------------------------+
uint8_t const *tud_descriptor_device_qualifier_cb(void) {
    return NULL;  // CH32V307 只支持高速，不支持退回全速，STALL 此请求
}

//--------------------------------------------------------------------+
// TinyUSB String Descriptor 回调（路由）
//--------------------------------------------------------------------+
static uint16_t _desc_str[32 + 1];

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    size_t chr_count;

    // HID 模式的字符串描述符表
    static char const *hid_string_desc_arr[] = {
        (const char *)ps4_string_language,
        (const char *)ps4_string_manufacturer,
        (const char *)ps4_string_product,
        NULL,  // serial
    };
    size_t hid_string_count = sizeof(hid_string_desc_arr) / sizeof(hid_string_desc_arr[0]);

    // CDC 模式的字符串描述符表
    static char const *cdc_string_desc_arr[] = {
        (const char *)cdc_string_language,
        (const char *)cdc_string_manufacturer,
        (const char *)cdc_string_product,
        NULL,  // serial
        (const char *)cdc_string_cdc_interface,
    };
    size_t cdc_string_count = sizeof(cdc_string_desc_arr) / sizeof(cdc_string_desc_arr[0]);

    // 根据模式选择字符串表
    char const **string_arr;
    size_t string_count;
    if (current_mode == USB_MODE_HID) {
        string_arr = hid_string_desc_arr;
        string_count = hid_string_count;
    } else {
        string_arr = cdc_string_desc_arr;
        string_count = cdc_string_count;
    }

    switch (index) {
        case 0: // LANGID
            memcpy(&_desc_str[1], string_arr[0], 2);
            chr_count = 1;
            break;

        case 3: { // Serial Number（硬编码，因为 board_init.c 没实现 board_usb_get_serial）
            static const char serial[] = "00000001";
            chr_count = strlen(serial);
            for (size_t i = 0; i < chr_count; i++) {
                _desc_str[1 + i] = serial[i];
            }
            break;
        }

        default:
            if (index >= string_count) {
                return NULL;
            }
            const char *str = string_arr[index];
            if (str == NULL) return NULL;

            chr_count = strlen(str);
            size_t const max_count = sizeof(_desc_str) / sizeof(_desc_str[0]) - 1;
            if (chr_count > max_count) chr_count = max_count;

            for (size_t i = 0; i < chr_count; i++) {
                _desc_str[1 + i] = str[i];
            }
            break;
    }

    _desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * chr_count + 2));
    return _desc_str;
}