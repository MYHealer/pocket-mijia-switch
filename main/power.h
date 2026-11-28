/**
 * @file power.h
 * @brief Light sleep 休眠/唤醒管理（BLE 广播保持，米家随时可用）
 *        唤醒源：CONFIRM(GPIO3)=亮屏, BACK(GPIO10)=仅米家不亮屏
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化 GPIO 唤醒源（低电平触发，内部上拉已由 input_init 配置）。 */
void power_init(void);

/** 主循环每轮调用：累计 idle；超时则息屏进 light sleep，唤醒后返回。
 *  返回值：本次是否刚从休眠中唤醒（供主循环决定是否强制刷新显示）。 */
bool power_tick(void);

/** 任意用户输入时调用，重置 idle 计时。 */
void power_feed(void);

/** 禁止休眠（对时等敏感操作期间）：inhibit=true 暂停自动休眠。 */
void power_inhibit_sleep(bool inhibit);

/** 手动锁屏（CONFIRM 键亮屏时按下）：立即息屏进 light sleep，唤醒后返回。 */
void power_lock_now(void);

/** 查询最近一次唤醒源是否为 CONFIRM（亮屏键）。 */
bool power_woke_by_confirm(void);

/** 查询最近一次唤醒源是否为 BACK（米家键，不亮屏）。 */
bool power_woke_by_back(void);

#ifdef __cplusplus
}
#endif
