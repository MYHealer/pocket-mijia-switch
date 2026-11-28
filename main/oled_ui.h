/**
 * @file oled_ui.h
 * @brief SH1106 128x64 OLED 显示层（时间页 + 菜单页）
 */
#pragma once

#include "esp_err.h"
#include "i2c_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t oled_ui_init(i2c_master_bus_handle_t bus);

/** 配网引导页：AP 名称/密码 + 网关地址 + 连接提示。 */
void oled_ui_show_provision(void);

/** 时间页：大字 HH:MM + 日期 + 底部状态 */
void oled_ui_show_time(int hour, int min, int year, int mon, int day,
                       bool synced, bool wifi_ok, bool mijia_on, bool vib_on);

/** 菜单页：标题 + 可滚动项 + 底部状态 */
void oled_ui_show_menu(const char *title, const char *items[], int count, int index,
                       bool mijia_on, bool vib_on);

/** 开机提示 */
void oled_ui_show_startup(const char *line);

/** OLED 睡眠/唤醒（light sleep 前后）：0xAE 息屏 / 0xAF 亮屏 */
void oled_ui_set_power(bool on);

#ifdef __cplusplus
}
#endif
