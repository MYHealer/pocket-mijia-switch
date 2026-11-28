/**
 * @file wifi_port.h
 * @brief WiFi 配网(SoftAP + HTTP) / STA / SNTP 时间 / 通用配置 NVS
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化事件循环、WIFI driver；有凭据进 STA，无凭据进 SoftAP 配网。 */
esp_err_t wifi_port_init(void);

/** 强制进入 SoftAP 配网模式（供「重新配网」入口调用）。 */
void wifi_port_start_ap(void);

/** 清除 WiFi 凭据与通用配置，重启后进入 SoftAP 配网（菜单 RESET 调用）。 */
void wifi_port_reset_config(void);

/** 临时开 WiFi 对时一次：连 STA→等 SNTP→关 WiFi（菜单 TIME SYNC 调用，阻塞）。 */
void wifi_port_timesync_once(void);

/** 当前是否处于 SoftAP 配网态（无 WiFi 凭据）：OLED 据此显示配网引导页。 */
bool wifi_port_is_provisioning(void);

bool wifi_port_is_connected(void);
bool wifi_port_time_synced(void);

/** 取本地时间（已应用 CST-8）；未同步时返回 epoch 起始，调用方看 synced 标志。 */
void wifi_port_get_time(int *hour, int *min, int *year, int *mon, int *day, int *wday);

/** 通用布尔配置（namespace "pwcfg"），供 mijia_on / vib_on 使用。 */
bool wifi_port_config_get_bool(const char *key, bool def);
void wifi_port_config_set_bool(const char *key, bool val);

#ifdef __cplusplus
}
#endif
