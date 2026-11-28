/**
 * @file drv2605.h
 * @brief DRV2605L 触觉驱动器（I2C 0x5A，EN=GPIO7）
 */
#pragma once

#include "esp_err.h"
#include "i2c_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 拉高 EN、探测 0x5A、复位并设为内部触发模式。 */
esp_err_t drv2605_init(i2c_master_bus_handle_t bus);

/** 硬件使能/关断（GPIO7 EN）。 */
void drv2605_set_enabled(bool on);

/** 先拉高 EN 再重写 LRA 开环寄存器配置（休眠唤醒后恢复用）。 */
void drv2605_wake(void);

/** 播放一次点击波形（ROM 库 A 的 Strong Click）。内部自动使能。 */
void drv2605_play_click(void);

/** 闹钟：规律振动 n 下（每次 click 间隔约 400ms）。非阻塞。 */
void drv2605_play_pattern(int times);

/** 闹钟：满幅(v1.0 强度) + 节奏振动 3 下；振完自动恢复按键限流值。 */
void drv2605_alarm(void);

/** 立即停止波形输出。 */
void drv2605_stop(void);

/** 诊断用：进 RTP 模式，以满幅交替驱动 ms 毫秒，绕开 ROM 库/GO 触发。 */
void drv2605_rtp_test(uint32_t ms);

/** 直流自检：切 ERM 开环 RTP 满幅，OUT+ 持续输出约 2.5V DC，供万用表测量。 */
void drv2605_dc_on(void);

/** 停止直流自检，恢复 LRA 开环内部触发配置。 */
void drv2605_dc_off(void);

#ifdef __cplusplus
}
#endif
