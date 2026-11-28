/**
 * @file i2c_bus.h
 * @brief 共享 I2C 总线（SDA=GPIO4 / SCL=GPIO5）— OLED(0x3C) 与 DRV2605L(0x5A) 共用
 */
#pragma once

#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化共享 I2C 总线（400kHz），幂等。返回总线句柄。 */
esp_err_t i2c_bus_init(i2c_master_bus_handle_t *out_bus);

/** 在共享总线上添加一个从设备（addr 为 7-bit），返回设备句柄。 */
esp_err_t i2c_bus_add_dev(i2c_master_bus_handle_t bus, uint8_t addr,
                          i2c_master_dev_handle_t *out_dev);

/** 共享总线互斥锁：OLED 在主 task、DRV2605 在后台 task，并发访问同一
 *  I2C 总线会让驱动的 FSM 状态错乱（ESP_ERR_INVALID_STATE）。所有传输
 *  前后必须成对加锁/解锁。 */
void i2c_bus_lock(void);
void i2c_bus_unlock(void);

#ifdef __cplusplus
}
#endif
